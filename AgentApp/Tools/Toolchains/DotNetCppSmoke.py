"""Offline compilation checks for the packaged .NET and C++ skills."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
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


def check_rebuild(root, verify, library):
    """A separate managed dependency must be supplied explicitly and remain identifiable."""
    dependency = root / "dependencies/Library.dll"
    dependency.parent.mkdir()
    dependency.write_bytes(library)
    project = root / "consumer/Consumer.csproj"
    project.parent.mkdir()
    project.write_text("""<Project Sdk="Microsoft.NET.Sdk">
      <PropertyGroup><TargetFramework>netstandard2.0</TargetFramework></PropertyGroup>
      <ItemGroup><Reference Include="Library"><HintPath>../dependencies/Library.dll</HintPath></Reference></ItemGroup>
    </Project>""", encoding="utf-8")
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


def smoke(tools, folder, public_package=None):
    scripts = {}
    for name in ("dotnet", "cpp"):
        relative = Path(name + "-engineering") / "scripts" / (name + ".py")
        path = tools.parent / "AgentSkills" / relative
        source = Path(__file__).resolve().parents[1] / "Skills" / relative
        expected = {file.name for file in source.parent.glob("*.py")}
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
        if args[0].startswith("prepare-") or args[0] in ("reconstruct", "verify-build"):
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
    check_rebuild(root, verify, original)
    # Destructive negative checks run only in a miniature disposable .NET layout.
    isolated = folder / "AgentSkills/dotnet-engineering/scripts/dotnet.py"
    isolated.parent.mkdir(parents=True)
    for name in ("dotnet.py", "rebuild.py"):
        shutil.copyfile(scripts["dotnet"].with_name(name), isolated.with_name(name))
    scripts["dotnet"] = isolated
    absent = json.loads(verify("dotnet", "probe"))
    assert not absent["netstandard20Feed"]["ready"] and not absent["ilspycmd"]["ready"]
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
    if llvm.exists() or cpp["clang"]:
        (root / "syntax.cpp").write_text("#include <stddef.h>\nstatic_assert(sizeof(size_t) == sizeof(void*));\n")
        verify("cpp", "syntax", "syntax.cpp")
        (root / "syntax.cpp").write_text('static_assert(false, "syntax negative check");\n')
        invalid = verify("cpp", "syntax", "syntax.cpp", success=False)
        assert b"syntax negative check" in invalid
    else:
        print("Not installed: clang")
    for key, action in (("clangFormat", "format-check"), ("clangTidy", "tidy")):
        if cpp[key]:
            verify("cpp", action, "main.cpp")
        else:
            print("Not installed:", key)
    for generator in ("vs", "ninja"):
        verify("cpp", "configure", ".", "--build-dir", generator, "--generator", generator)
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
