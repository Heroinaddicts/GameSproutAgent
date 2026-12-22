"""Offline compilation checks for the packaged .NET and C++ skills."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import zipfile


def report(verify, stage, *args, project=None):
    success = stage in {"exported", "verified"}
    reply = json.loads(verify("dotnet", *args, success=success))
    assert reply["ok"] is success and reply["stage"] == stage, (args[0], stage, reply.get("stage"))
    assert "InvalidatedSource" not in str(reply)
    for row in reply["projects"]:
        for issue in row["diagnostics"]:
            assert set(issue) == {"code", "severity", "count"} and issue["count"] > 0
        if stage != "verified":
            assert row["artifact"]["verified"] is False
    if project is not None:
        row, = reply["projects"]
        assert Path(row["project"]) == Path(project)
        if stage == "exported":
            assert row["sourceFiles"] > 0 and row["restore"] == row["build"] == "not_run"
        elif stage == "verified":
            assert row["restore"] == row["build"] == "passed"
            artifact = row["artifact"]
            assert artifact["verified"] is True and artifact["bytes"] > 0
            assert artifact["assembly"] == Path(project).stem and artifact["retained"] is ("--output" in args)
            assert re.fullmatch("[0-9a-f]{64}", artifact["sha256"])
        return row


def zstdnet(package, root, verify):
    """Optional public case. Only copy the exact managed input, never import or run it."""
    raw = package.read_bytes()
    if hashlib.sha256(raw).hexdigest() != "52d677e167451e5afff40864005784ccd151c7b395d67c7daae9c14aa9c8164c":
        raise ValueError("Expected the original ZstdNet 1.6.0 NuGet package")
    with zipfile.ZipFile(io.BytesIO(raw)) as archive:
        original = archive.read("lib/netstandard2.1/ZstdNet.dll")
    assembly = root / "ZstdNet.dll"
    assembly.write_bytes(original)
    project = root / "Rebuilt/ZstdNet.csproj"
    exported = report(verify, "exported", "reconstruct", assembly.name, "--output", "Rebuilt",
                      project=project.relative_to(root))
    assert "netstandard2.1" in project.read_text(encoding="utf-8-sig")
    sources = list(project.parent.rglob("*.cs"))
    assert len(sources) == exported["sourceFiles"]
    assert any("libzstd" in p.read_text(encoding="utf-8-sig") for p in sources)
    built = report(verify, "verified", "verify-build", project.relative_to(root), project=project.relative_to(root))
    assert assembly.read_bytes() == original and package.read_bytes() == raw
    print("ZstdNet 1.6.0 netstandard2.1", len(sources), "sources, input", hashlib.sha256(original).hexdigest(),
          "compiled", built["artifact"]["sha256"])


def check_set(root, verify, library, consumer):
    folder = root / "inputs"
    folder.mkdir()
    (folder / "Library.dll").write_bytes(library)
    (folder / "Consumer.dll").write_bytes(consumer)
    export = ("reconstruct-set", "inputs", "--output", "Group")
    build = ("verify-set", "Group", "--output")
    for bad in (("reconstruct-set", "../", "--output", "Group"),
                ("reconstruct-set", "inputs", "--output", "../unsafe")):
        report(verify, "input", *bad)
    assert not (root / "Group").exists()
    (folder / "Other.dll").write_bytes(library)
    report(verify, "conflict", *export)
    assert not (root / "Group").exists()
    (folder / "Other.dll").unlink()
    exported = json.loads(verify("dotnet", *export))
    assert exported["ok"] and exported["stage"] == "exported"
    assert exported["graph"] == {"order": ["Library", "Consumer"],
                                 "edges": {"Library": [], "Consumer": ["Library"]}}
    assert all(r["build"] == r["restore"] == "not_run" for r in exported["projects"])
    group = root / "Group"
    assert not list(group.rglob("*.dll"))
    project = group / "Consumer" / "Consumer.csproj"
    assert '../Library/Library.csproj' in project.read_text(encoding="utf-8")
    state = {p: p.read_bytes() for p in group.rglob("*") if p.is_file()}
    result = json.loads(verify("dotnet", *build, "Product"))
    assert result["ok"] and result["stage"] == "verified" and result["graph"] == exported["graph"]
    rows = {r["assembly"]: r for r in result["projects"]}
    assert rows["Consumer"]["resources"] == {"expected": 2, "actual": 2, "verified": True}
    for key in ("Library", "Consumer"):
        row = rows[key]
        assert row["targetFramework"] == "netstandard2.0" and row["sarif"]["version"] == "2.1.0"
        assert row["restore"] == row["build"] == "passed"
        assert row["artifact"]["verified"] and row["artifact"]["retained"]
        built = (root / "Product" / (key + ".dll")).read_bytes()
        assert hashlib.sha256(built).hexdigest() == row["artifact"]["sha256"]
    assert all(p.read_bytes() == before for p, before in state.items())
    report(verify, "input", *build, "Product")
    baseline = group / "Library" / "Library.csproj"
    for stage, tag in (("cycle", '<ItemGroup><ProjectReference Include="../Consumer/Consumer.csproj"/></ItemGroup>'),
                       ("input", '<Import Project="unknown.targets"/>'),
                       ("input", '<ItemGroup><ProjectReference Include="../../other.csproj"/></ItemGroup>')):
        baseline.write_bytes(state[baseline].replace(b"</Project>", tag.encode() + b"</Project>"))
        report(verify, stage, *build, "Rejected")
        baseline.write_bytes(state[baseline])
    resource, = list(group.rglob("*.resx"))
    resource.write_bytes(state[resource].replace(b"SampleValue", b"OtherValue"))
    assert resource.read_bytes() != state[resource]
    report(verify, "resources", *build, "Rejected")
    resource.write_bytes(state[resource])
    file = next(baseline.parent.rglob("*.cs"))
    file.write_bytes(state[file] + b"\n#error InvalidatedSource\n")
    failed = json.loads(verify("dotnet", *build, "Rejected", success=False))
    assert failed["stage"] == "compile" and "InvalidatedSource" not in str(failed)
    rows = {r["assembly"]: r for r in failed["projects"]}
    assert any(f["code"] == "CS1029" for f in rows["Library"]["sarif"]["locations"])
    assert rows["Consumer"]["stage"] == "blocked" and rows["Consumer"]["build"] == "not_run"
    assert not (root / "Rejected").exists()
    assert (folder / "Consumer.dll").read_bytes() == consumer and (folder / "Library.dll").read_bytes() == library

    # Preserve a compiled binary resource as opaque data. A linked ResXFileRef
    # must never be followed, even if it is in the reviewer's working directory.
    direct = root / "binary"
    direct.mkdir()
    resource, = (root / "consumer/obj/Release/netstandard2.0").glob("*.resources")
    shutil.copyfile(resource, direct / "Text.resources")
    (direct / "Binary.cs").write_text("public class Binary { }")
    (direct / "Binary.csproj").write_text("""<Project Sdk="Microsoft.NET.Sdk">
      <PropertyGroup><TargetFramework>netstandard2.0</TargetFramework></PropertyGroup>
      <ItemGroup><EmbeddedResource Include="Text.resources" LogicalName="Binary.Text.resources" /></ItemGroup>
    </Project>""")
    binary = "binary/Binary.csproj"
    result = report(verify, "verified", "verify-build", binary, project=binary)
    assert result["resources"] == {"expected": 1, "actual": 1, "verified": True}
    (direct / "Linked.resx").write_text(
        '<root><data name="x" type="System.Resources.ResXFileRef"><value>../outside</value></data></root>')
    report(verify, "input", "verify-build", binary)


def check_rebuild(root, verify, library):
    """A separate managed dependency must be supplied explicitly and remain identifiable."""
    dependency = root / "dependencies/Library.dll"
    dependency.parent.mkdir()
    dependency.write_bytes(library)
    project = root / "consumer/Consumer.csproj"
    project.parent.mkdir()
    project.write_text("""<Project Sdk="Microsoft.NET.Sdk">
      <PropertyGroup><TargetFramework>netstandard2.0</TargetFramework></PropertyGroup>
      <ItemGroup><Reference Include="Library"><HintPath>../dependencies/Library.dll</HintPath></Reference>
      <EmbeddedResource Include="data.txt" LogicalName="sample.txt" /></ItemGroup>
    </Project>""", encoding="utf-8")
    (project.parent / "data.txt").write_text("plain resource", encoding="utf-8")
    (project.parent / "Words.resx").write_text(
        '<root><data name="Sample"><value>SampleValue</value></data></root>', encoding="utf-8")
    (project.parent / "Consumer.cs").write_text(
        "public sealed class Consumer : Library { public int Compute() => Value + 2; }", encoding="utf-8")
    verify("dotnet", "restore", "consumer/Consumer.csproj")
    verify("dotnet", "build", "consumer/Consumer.csproj")
    # This source project deliberately refers to a sibling directory. The
    # restricted build verifier may only import files in its own project.
    report(verify, "input", "verify-build", "consumer/Consumer.csproj")
    original = (project.parent / "bin/Release/netstandard2.0/Consumer.dll").read_bytes()
    assembly = root / "input/Consumer.dll"
    assembly.parent.mkdir()
    assembly.write_bytes(original)
    command = ("reconstruct", "input/Consumer.dll", "--output")
    refs = ("--references", "dependencies")
    outside = root.parent / "outside"
    for denied in ((*command, "../outside", *refs),
                   (*command, "Denied", "--references", "../"),
                   ("reconstruct", str(assembly), "--output", "Denied", *refs),
                   ("reconstruct", "consumer/Consumer.cs", "--output", "Denied")):
        report(verify, "input", *denied)
        assert not outside.exists() and not (root / "Denied").exists()

    report(verify, "exported", *command, "Missing", project="Missing/Consumer.csproj")
    missing = report(verify, "dependencies", "verify-build", "Missing/Consumer.csproj",
                     project="Missing/Consumer.csproj")
    assert missing["restore"] == "passed" and missing["build"] == "failed"
    assert missing["unresolvedReferences"] == 1
    rebuilt = root / "Rebuilt/Consumer.csproj"
    exported = report(verify, "exported", *command, "Rebuilt", *refs, project=rebuilt.relative_to(root))
    assert (rebuilt.parent / "references/Library.dll").read_bytes() == library
    sources = list(rebuilt.parent.rglob("*.cs"))
    assert len(sources) == exported["sourceFiles"]
    source, = [s for s in sources if "Compute" in s.read_text(encoding="utf-8-sig")]
    before = {s: s.read_bytes() for s in [rebuilt, *sources]}
    report(verify, "input", *command, "Rebuilt", *refs)
    assert all(s.read_bytes() == data for s, data in before.items())
    build = ("verify-build", "Rebuilt/Consumer.csproj")
    (root / "packages").mkdir()
    report(verify, "input", *build, "--feed", "../")
    report(verify, "input", *build, "--output", "../outside")
    assert not outside.exists()
    built = report(verify, "verified", *build, "--feed", "packages", "--output", "Artifacts", project=build[1])
    result, = (root / "Artifacts").rglob("Consumer.dll")
    compiled = result.read_bytes()
    assert len(compiled) == built["artifact"]["bytes"] and compiled.startswith(b"MZ")
    assert hashlib.sha256(compiled).hexdigest() == built["artifact"]["sha256"]
    report(verify, "input", *build, "--output", "Artifacts")
    # Leave any prior artifacts and restore the timestamp. A new source error
    # must never be reported as a successful verification of that binary.
    stamp = source.stat()
    source.write_bytes(before[source] + b"\n#error InvalidatedSource\n")
    os.utime(source, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
    failed = report(verify, "compile", *build, "--output", "Failed", project=build[1])
    assert failed["restore"] == "passed" and failed["build"] == "failed"
    assert any(issue["code"] == "CS1029" for issue in failed["diagnostics"])
    assert result.read_bytes() == compiled and not (root / "Failed").exists()
    assert assembly.read_bytes() == original and dependency.read_bytes() == library
    check_set(root, verify, library, original)

    # Prove an explicitly supplied local package is used and cannot survive
    # in the next verification through the user's or the previous build's cache.
    package = root / "packages/Library.1.0.0.nupkg"
    shutil.copyfile(root / "reference.nupkg", package)
    project.write_text("""<Project Sdk="Microsoft.NET.Sdk">
      <PropertyGroup><TargetFramework>netstandard2.0</TargetFramework></PropertyGroup>
      <ItemGroup><PackageReference Include="Library" Version="1.0.0" /></ItemGroup>
    </Project>""", encoding="utf-8")
    local = ("verify-build", "consumer/Consumer.csproj", "--feed", "packages")
    report(verify, "verified", *local, project=local[1])
    package.unlink()
    missing = report(verify, "restore", *local, project=local[1])
    assert missing["restore"] == "failed" and missing["build"] == "not_run"
    assert any(issue["code"] == "NU1101" for issue in missing["diagnostics"])


def targets(root, verify):
    folder = root / "two targets"
    folder.mkdir()
    project = folder / "Dual.csproj"
    project.write_text('<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                       '<TargetFrameworks>netstandard2.0;net8.0</TargetFrameworks></PropertyGroup></Project>')
    source = folder / "Dual.cs"
    source.write_text("public class Dual { public int Value => 1; }")
    command = ("verify-build", "two targets/Dual.csproj", "--output")
    built = json.loads(verify("dotnet", *command, "Two"))
    assert built["ok"] and built["stage"] == "verified" and len(built["projects"]) == 2
    for tfm, row in zip(("netstandard2.0", "net8.0"), built["projects"]):
        assert row["targetFramework"] == tfm and row["stage"] == "verified"
        assert row["artifact"]["verified"] and row["artifact"]["retained"]
        assert row["artifact"]["sha256"] == hashlib.sha256((root / "Two" / tfm / "Dual.dll").read_bytes()).hexdigest()
    source.write_text("#if NET8_0\n#error InvalidatedSource\n#endif\npublic class Dual {}")
    failed = json.loads(verify("dotnet", *command, "Unpublished", success=False))
    first, second = failed["projects"]
    assert first["stage"] == "verified" and not first["artifact"]["retained"]
    assert first["targetFramework"] == "netstandard2.0" and second["targetFramework"] == "net8.0"
    assert second["stage"] == "compile" and any(d["code"] == "CS1029" for d in second["diagnostics"])
    assert not (root / "Unpublished").exists() and "InvalidatedSource" not in str(failed)
    project.write_text(project.read_text().replace("net8.0", "netstandard2.0"))
    report(verify, "input", *command, "Duplicate")


def check_commands(root, verify):
    (root / "include files").mkdir()
    (root / "include files/options.h").write_text("_Static_assert(MODE == 3, \"configuration\");")
    c_source = '#include "options.h"\nint f(void) { int class = MODE; return class; }'
    (root / "translation.c").write_text(c_source)
    compdb = root / "compile_commands.json"
    args = ["clang", "-I", "include files", "-DMODE=3", "-std=c17", "translation.c"]
    entry = dict(directory=str(root), file="translation.c", arguments=args)
    command = ("syntax", "translation.c", "--compile-commands", compdb.name)
    for row in (entry, dict(directory=str(root), file="translation.c", command=subprocess.list2cmdline(args))):
        compdb.write_text(json.dumps([row]))
        verify("cpp", *command)
    for driver, override, ok in (("clang++", [], False), ("g++", ["-x", "c"], True),
                                 ("clang++", ["/TC"], True)):
        values = [driver, *override, "-c", *args[1:4], "translation.c"]
        compdb.write_text(json.dumps([dict(entry, arguments=values)]))
        verify("cpp", *command, success=ok)
    (root / "translation.c").write_text("template<class T> T twice(T x) { return x+x; }")
    for driver, override, ok in (("clang++", [], True), ("g++.exe", [], True), ("c++", [], True),
                                 ("clang", [], False), ("clang++", ["-x", "c"], False),
                                 ("cl.exe", ["/TP"], True)):
        values = [driver, *override, "-c", "translation.c"]
        compdb.write_text(json.dumps([dict(entry, arguments=values)]))
        verify("cpp", *command, success=ok)
    assert not (root / "translation.obj").exists() and not (root / "translation.o").exists()
    (root / "translation.c").write_text(c_source)
    for bad in (["cmd", "/c", "echo", "not-a-compiler"], [*args, "@other.rsp"], [*args, "-I", "../"],
                [*args, "-Xclang", "-load", "plugin.dll"], [*args, "-o", "../artifact"]):
        compdb.write_text(json.dumps([dict(entry, arguments=bad)]))
        verify("cpp", *command, success=False)
    compdb.write_text(json.dumps([entry, entry]))
    verify("cpp", *command, success=False)
    compdb.unlink()


def smoke(tools, folder, public_package=None):
    scripts = {}
    skills = Path(__file__).resolve().parents[1] / "Skills"
    declared = runpy.run_path(str(skills / "deploy.py"))["SKILLS"]
    for name in ("dotnet", "cpp"):
        relative = Path(name + "-engineering") / "scripts" / (name + ".py")
        path = tools.parent / "AgentSkills" / relative
        source = skills / relative
        expected = set(declared[name + "-engineering"])
        if source.name not in expected or {file.name for file in path.parent.iterdir()} != expected:
            raise ValueError(f"Unexpected deployed skill files: {name}")
        for filename in expected:
            deployed = path.parent / filename
            if deployed.resolve(strict=True) != deployed or deployed.read_bytes() != (source.parent / filename).read_bytes():
                raise ValueError(f"Missing or changed deployed skill: {name}/{filename}")
        scripts[name] = path
    root = folder / "临时 project"
    root.mkdir()
    env = {k: str(folder) for k in ("TEMP", "TMP", "APPDATA", "LOCALAPPDATA", "HOME", "USERPROFILE")}
    env.update(PATH=str(folder / "no-path"), DOTNET_ROOT=str(folder / "no-sdk"),
               NUGET_PACKAGES=str(folder / "no-cache"), CMAKE_GENERATOR="unavailable")

    def verify(name, *args, success=True):
        result = subprocess.run([sys.executable, "-I", "-S", "-B", scripts[name], *args], cwd=root,
                                env=env, capture_output=True, stdin=subprocess.DEVNULL, timeout=90)
        if args[0].startswith("prepare-") or args[0] in ("reconstruct", "verify-build", "reconstruct-set", "verify-set"):
            if (result.returncode == 0) != success or result.stderr:
                raise AssertionError((args[0], result.returncode))
            print(name, args[0], "exit", result.returncode, flush=True)
            return result.stdout
        if (result.returncode == 0) != success:
            raise AssertionError((args, result.returncode, result.stdout[-1400:], result.stderr[-900:]))
        print(name, *args, "exit", result.returncode, flush=True)
        return result.stdout + result.stderr if not success else result.stdout

    if public_package is not None:
        return zstdnet(public_package, root, verify)
    feed = tools / "nuget"
    inventory = json.loads(verify("dotnet", "probe"))
    assert inventory["apiCompat"]["ready"]
    assert Path(inventory["apiCompat"]["path"]) == tools / "apicompat/Microsoft.DotNet.ApiCompat.Tool.dll"
    assert inventory["ilspycmd"]["ready"] and Path(inventory["ilspycmd"]["path"]) == tools / "ilspycmd/ilspycmd.dll"
    manifest = inventory["netstandard20Feed"]
    assert manifest["ready"] and Path(manifest["path"]) == feed

    (root / "NuGet.Config").write_text('<configuration><packageSources><add key="ignore" '
                                       'value="missing_source"/></packageSources></configuration>')
    project = "Library.csproj"
    (root / project).write_text("""<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>
      <TargetFramework>netstandard2.0</TargetFramework>
      <GeneratePackageOnBuild>true</GeneratePackageOnBuild>
      <RestoreSources>unused_source</RestoreSources>
      <RestoreAdditionalProjectSources>unused_additional</RestoreAdditionalProjectSources>
    </PropertyGroup></Project>""")
    source = root / "Library.cs"
    source.write_text("public class Library { public int Value => 1; }")
    verify("dotnet", "restore", project)
    restored = json.loads((root / "obj/project.assets.json").read_bytes())
    assert [Path(s) for s in restored["project"]["restore"]["sources"]] == [feed]
    assert set(restored["libraries"]) == {"NETStandard.Library/2.0.3", "Microsoft.NETCore.Platforms/1.1.0"}
    assert json.loads(verify("dotnet", "dependencies", project))["projects"]
    verify("dotnet", "build", project, "--sarif")
    assembly = "bin/Release/netstandard2.0/Library.dll"
    original = (root / assembly).read_bytes()
    (root / "Baseline.dll").write_bytes(original)
    compare = ("api-compare", assembly, "--baseline", "Baseline.dll")
    same = json.loads(verify("dotnet", *compare))
    assert same["strict"] and same["compatible"] is True and same["leftSha256"] == same["rightSha256"]
    assert not same["diagnostics"]
    assert json.loads((root / "obj/agentapp-dotnet/Library.sarif").read_bytes())["version"] == "2.1.0"
    args = ("prepare-import", assembly, "--method", "0x06000001", "--output", "methods.json")
    summary = json.loads(verify("dotnet", *args))
    assert summary == {"ok": True, "operation": "import_managed_reconstruction", "accepted": 1}
    stored = (root / "methods.json").read_bytes()
    document = json.loads(stored)
    assert set(document) == {"decompiler", "methods"} and len(document["methods"]) == 1
    assert document["decompiler"]["name"] == "Microsoft ILDasm"
    method = document["methods"][0]
    assert method["token"] == "0x06000001" and method["reconstruction"]["kind"] == "decompiled-il"
    assert ".method" in method["reconstruction"]["text"]
    assert len(method["signature_sha256"]) == len(method["normalized_il_sha256"]) == 64
    for denied in (args, (*args[:-1], "../outside.json"),
                   ("prepare-observations", assembly, "--evidence", "methods.json", "--output", "denied.json"),
                   ("prepare-import", assembly, "--method", "0x06ffffff", "--output", "denied.json")):
        declined = json.loads(verify("dotnet", *denied, success=False))
        assert set(declined) == {"ok", "diagnostic"} and not declined["ok"]
        assert not any(item in declined["diagnostic"] for item in ("Library", "methods.json", "0x", str(root)))
    assert (root / "methods.json").read_bytes() == stored and (root / assembly).read_bytes() == original
    assert not (root / "denied.json").exists() and not (folder / "outside.json").exists()
    shutil.copyfile(root / "bin/Release/Library.1.0.0.nupkg", root / "reference.nupkg")
    verify("dotnet", "api", project, "--baseline", "reference.nupkg")
    source.write_text("public class Library { }")
    verify("dotnet", "build", project)
    failure = verify("dotnet", "api", project, "--baseline", "reference.nupkg", success=False)
    assert b"CP0002" in failure
    changed = json.loads(verify("dotnet", *compare, success=False))
    assert changed["strict"] and changed["compatible"] is False and changed["leftSha256"] != changed["rightSha256"]
    assert any(d["code"] == "CP0002" for d in changed["diagnostics"])
    targets(root, verify)
    check_rebuild(root, verify, original)
    # Destructive negative checks run only in a miniature disposable .NET layout.
    isolated = folder / "AgentSkills/dotnet-engineering/scripts/dotnet.py"
    isolated.parent.mkdir(parents=True)
    shutil.copyfile(tools.parent / "AgentSkills/manifest.json", folder / "AgentSkills/manifest.json")
    for name in ("dotnet.py", "rebuild.py", "multi.py", "host_tools.py"):
        shutil.copyfile(scripts["dotnet"].with_name(name), isolated.with_name(name))
    scripts["dotnet"] = isolated
    absent = json.loads(verify("dotnet", "probe"))
    assert not absent["netstandard20Feed"]["ready"] and not absent["ilspycmd"]["ready"]
    assert not absent["apiCompat"]["ready"]
    assert json.loads(verify("dotnet", *compare, success=False))["compatible"] is None
    report(verify, "toolchain", "reconstruct", assembly, "--output", "MissingTool")
    assert not (root / "MissingTool").exists()
    damaged = shutil.copytree(tools / "ilspycmd", folder / "EngineeringTools/ilspycmd")
    with (damaged / "ICSharpCode.Decompiler.dll").open("ab") as stream:
        stream.write(b"altered")
    assert not json.loads(verify("dotnet", "probe"))["ilspycmd"]["ready"]
    report(verify, "toolchain", "reconstruct", assembly, "--output", "ChangedTool")
    assert not (root / "ChangedTool").exists()
    bad_feed = folder / "EngineeringTools/nuget"
    bad_feed.mkdir(parents=True)
    for filename in manifest["packages"]:
        shutil.copyfile(feed / filename, bad_feed / filename)
    (bad_feed / manifest["packages"][0]).write_bytes(b"invalid")
    assert not json.loads(verify("dotnet", "probe"))["netstandard20Feed"]["ready"]
    verify("dotnet", "restore", project, success=False)
    verify("dotnet", "build", "../Library.csproj", success=False)

    (root / "CMakeLists.txt").write_text("""cmake_minimum_required(VERSION 3.25)
project(Sample LANGUAGES CXX)
add_executable(little main.cpp)
enable_testing()
add_test(NAME arithmetic COMMAND little)
""")
    source = root / "main.cpp"
    source.write_text("#include <cstdint>\nint main() { return std::uint32_t{2} + 3 != 5; }\n")
    cpp = json.loads(verify("cpp", "probe"))
    llvm = tools / "llvm"
    if llvm.exists():
        assert Path(cpp["llvmPackage"]) == llvm
        assert Path(cpp["clang"]) == llvm / "bin/clang.exe"
        assert Path(cpp["clangCl"]) == llvm / "bin/clang-cl.exe"
        assert Path(cpp["clangFormat"]) == llvm / "bin/clang-format.exe"
        assert Path(cpp["clangTidy"]) == llvm / "bin/clang-tidy.exe"
    assert cpp["clang"] and cpp["clangFormat"] and cpp["clangTidy"]
    check_commands(root, verify)
    (root / "syntax.cpp").write_text("#include <stddef.h>\nstatic_assert(sizeof(size_t) == sizeof(void*));\n")
    verify("cpp", "syntax", "syntax.cpp")
    (root / "syntax.cpp").write_text('static_assert(false, "syntax negative check");\n')
    invalid = verify("cpp", "syntax", "syntax.cpp", success=False)
    assert b"syntax negative check" in invalid
    for action in ("format-check", "tidy"):
        verify("cpp", action, "main.cpp")
    for generator in ("vs", "ninja"):
        verify("cpp", "configure", ".", "--build-dir", generator, "--generator", generator)
        if generator == "ninja":
            verify("cpp", "syntax", "main.cpp", "--compile-commands", "ninja/compile_commands.json")
        verify("cpp", "build", generator)
        listing = json.loads(verify("cpp", "tests", generator))
        assert [t["name"] for t in listing["tests"]] == ["arithmetic"]
        verify("cpp", "test", generator)
    verify("cpp", "msbuild", "vs/little.vcxproj")
    source.write_text("int main() { return ; }\n")
    verify("cpp", "build", "ninja", success=False)
    verify("cpp", "configure", ".", "--build-dir", "../outside", success=False)
    assert not (folder / "outside").exists()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--zstdnet", type=Path, help="Only reconstruct and compile the pinned public 1.6.0 .nupkg")
    parser.add_argument("--scratch", type=Path, help="Existing isolated parent for temporary projects")
    args = parser.parse_args()
    if (not args.tools.is_absolute() or args.tools.name != "EngineeringTools"
            or args.tools.resolve(strict=True) != args.tools):
        parser.error("--tools must identify the verified EngineeringTools package beside AgentSkills")
    with tempfile.TemporaryDirectory(prefix="dotnet-cpp-smoke-", dir=args.scratch) as scratch:
        smoke(args.tools, Path(scratch), args.zstdnet)
