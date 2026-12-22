"""Compile temporary offline .NET Standard 2.0 and C++ projects with the two Codex skills."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def smoke(tools, folder):
    scripts = {}
    for name in ("dotnet", "cpp"):
        relative = Path(name + "-engineering") / "scripts" / (name + ".py")
        path = tools.parent / "AgentSkills" / relative
        source = Path(__file__).resolve().parents[1] / "Skills" / relative
        if path.resolve(strict=True) != path or path.read_bytes() != source.read_bytes():
            raise ValueError(f"Missing or changed deployed skill: {name}")
        scripts[name] = path
    root = folder / "临时 project"
    root.mkdir()
    env = {k: str(folder) for k in ("TEMP", "TMP", "APPDATA", "LOCALAPPDATA", "HOME", "USERPROFILE")}
    env.update(PATH=str(folder / "no-path"), DOTNET_ROOT=str(folder / "no-sdk"),
               NUGET_PACKAGES=str(folder / "no-cache"), CMAKE_GENERATOR="unavailable")

    def verify(name, *args, success=True):
        result = subprocess.run([sys.executable, "-I", "-S", "-B", scripts[name], *args], cwd=root,
                                env=env, capture_output=True, stdin=subprocess.DEVNULL, timeout=90)
        if (result.returncode == 0) != success:
            raise AssertionError((args, result.returncode, result.stdout[-1400:], result.stderr[-900:]))
        print(name, *args, "exit", result.returncode, flush=True)
        return result.stdout + result.stderr if not success else result.stdout

    feed = tools / "nuget"
    manifest = json.loads(verify("dotnet", "probe"))["netstandard20Feed"]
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
    assert (root / "bin/Release/netstandard2.0/Library.dll").is_file()
    assert json.loads((root / "obj/agentapp-dotnet/Library.sarif").read_bytes())["version"] == "2.1.0"
    shutil.copyfile(root / "bin/Release/Library.1.0.0.nupkg", root / "reference.nupkg")
    verify("dotnet", "api", project, "--baseline", "reference.nupkg")
    source.write_text("public class Library { }")
    verify("dotnet", "build", project)
    failure = verify("dotnet", "api", project, "--baseline", "reference.nupkg", success=False)
    assert b"CP0002" in failure
    # Destructive negative checks run only in a miniature disposable .NET layout.
    isolated = folder / "AgentSkills/dotnet-engineering/scripts/dotnet.py"
    isolated.parent.mkdir(parents=True)
    scripts["dotnet"] = shutil.copyfile(scripts["dotnet"], isolated)
    assert not json.loads(verify("dotnet", "probe"))["netstandard20Feed"]["ready"]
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
    args = parser.parse_args()
    if (not args.tools.is_absolute() or args.tools.name != "EngineeringTools"
            or args.tools.resolve(strict=True) != args.tools):
        parser.error("--tools must identify the verified EngineeringTools package beside AgentSkills")
    with tempfile.TemporaryDirectory(prefix="dotnet-cpp-smoke-") as scratch:
        smoke(args.tools, Path(scratch))
