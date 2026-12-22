"""Native Windows project checks via CMake, Visual Studio, CTest and LLVM."""
import argparse
import hashlib
import json
import os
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
COMMON = machine(r"\CurrentVersion\Explorer\Shell Folders", "Common AppData")
ARCH = {"win-arm64": "arm64", "win-amd64": "x64", "win32": "x86"}[sysconfig.get_platform()]
PLATFORM = {"arm64": "ARM64", "x64": "x64", "x86": "Win32"}[ARCH]
ROOT = Path.cwd().resolve()

# From LLVM's clang+llvm-23.1.7-aarch64-pc-windows-msvc.tar.zst, SHA-256
# 2e4f02678e1c895e9fcc86b2da544fb35b3622d8b2dc46a591b54980ed462d7b.
CLANG_SHA256 = "84b70bc7769968fa8c2ab66ef562cb8f546078b0a0e809fe01527d3d942a1b45"
HEADERS_SHA256 = "b142d85d6f6ff8acdf9ecb441dc9aef7047417c5df9e5aa418930ffeb32417d6"


def direct(path, *, directory=False):
    info = path.lstat()
    kind = stat.S_ISDIR(info.st_mode) if directory else stat.S_ISREG(info.st_mode) and info.st_nlink == 1
    if not kind or info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT or path.resolve(strict=True) != path:
        raise ValueError("Expected a direct, unlinked LLVM package path")
    return info


def file_digest(path):
    before = direct(path)
    with path.open("rb") as stream:
        if not os.path.samestat(before, os.fstat(stream.fileno())):
            raise ValueError("LLVM file replaced before verification")
        result = hashlib.file_digest(stream, "sha256").digest()
    after = direct(path)
    if not os.path.samestat(before, after) or before.st_mtime_ns != after.st_mtime_ns:
        raise ValueError("LLVM file changed during verification")
    return result


def packaged_llvm():
    skills = Path(__file__).absolute().parents[2]
    if skills.name != "AgentSkills":
        return None
    tools = skills.parent / "EngineeringTools"
    root = tools / "llvm"
    if not os.path.lexists(tools):
        return None
    direct(tools, directory=True)
    if not os.path.lexists(root):
        return None
    if ARCH != "arm64":
        raise ValueError("Bundled LLVM requires Windows ARM64")
    include = root / "lib/clang/23/include"
    for directory in (root, root / "bin", root / "lib", root / "lib/clang", include.parent, include):
        direct(directory, directory=True)
    programs = {"clang.exe", "clang-cl.exe"}
    if {p.name for p in (root / "bin").iterdir()} != programs:
        raise ValueError("Unexpected LLVM executable directory")
    for name in programs:
        if file_digest(root / "bin" / name).hex() != CLANG_SHA256:
            raise ValueError("LLVM executable SHA-256 mismatch")
    # Match every relative header name and byte digest from the pinned archive.
    pending, headers = [include], {}
    while pending:
        for item in pending.pop().iterdir():
            if stat.S_ISDIR(item.lstat().st_mode):
                direct(item, directory=True)
                pending.append(item)
            else:
                headers[item.relative_to(include).as_posix()] = file_digest(item)
    manifest = hashlib.sha256()
    for name in sorted(headers):
        manifest.update(name.encode() + b"\0" + headers[name])
    if manifest.hexdigest() != HEADERS_SHA256:
        raise ValueError("LLVM resource headers SHA-256 mismatch")
    return root


def tool(*paths):
    return next((p for p in paths if p.is_file() and p.resolve() == p), None)


def visual_studio():
    for version in sorted(PF.glob("Microsoft Visual Studio/*/*/VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt"), reverse=True):
        if not tool(version):
            continue
        vs = version.parents[3]
        tag = version.read_text(encoding="utf-8-sig").strip()
        if not re.fullmatch(r"\d+\.\d+\.\d+", tag):
            continue
        vc = vs / "VC/Tools/MSVC" / tag
        compiler = tool(vc / "bin" / ("Host" + ARCH) / ARCH / "cl.exe")
        host = {"arm64": "arm64", "x64": "amd64", "x86": ""}[ARCH]
        msbuild = tool(vs / "MSBuild/Current/Bin" / host / "MSBuild.exe")
        if compiler and msbuild and tool(vc / "lib" / ARCH / "libcmt.lib"):
            return vs, vc, compiler, msbuild
    return None, None, None, None


def inventory(*, check_clang):
    vs, vc, compiler, msbuild = visual_studio()
    kits = X86 / "Windows Kits/10"
    sdk = next((p.name for p in sorted((kits / "Lib").glob("10.*"), reverse=True)
                if tool(p / "um" / ARCH / "kernel32.lib") and tool(p / "ucrt" / ARCH / "ucrt.lib")
                and tool(kits / "Include" / p.name / "um/Windows.h")
                and tool(kits / "bin" / p.name / ARCH / "rc.exe")), None)
    bins = [PF / "CMake/bin"]
    llvm = [PF / "LLVM/bin"]
    ninja = [PF / "Ninja/ninja.exe"]
    if vs:
        cm = vs / "Common7/IDE/CommonExtensions/Microsoft/CMake"
        bins.append(cm / "CMake/bin")
        ninja.append(cm / "Ninja/ninja.exe")
        llvm.append(vs / "VC/Tools/Llvm" / ARCH / "bin")
    bundle = packaged_llvm() if check_clang else None
    compilers = [bundle / "bin"] if bundle else llvm
    cmake = tool(*(p / "cmake.exe" for p in bins))
    return dict(host=ARCH, vs=vs, vc=vc, compiler=compiler, msbuild=msbuild, sdk=sdk, kits=kits,
                cmake=cmake, ctest=tool(cmake.with_name("ctest.exe")) if cmake else None,
                ninja=tool(*ninja), clang=tool(*(p / "clang.exe" for p in compilers)),
                clangCl=tool(*(p / "clang-cl.exe" for p in compilers)), llvmPackage=bundle,
                clangFormat=tool(*(p / "clang-format.exe" for p in llvm)),
                clangTidy=tool(*(p / "clang-tidy.exe" for p in llvm)))


def local(value, new=False):
    path = Path(value)
    if path.anchor or ".." in path.parts or ":" in str(path):
        raise ValueError("Use a workspace-relative path")
    path = ROOT / path
    if path.resolve(strict=not new) != path or any(c in str(path) for c in ';,%$"'):
        raise ValueError("Path is outside the workspace or ambiguous to the build system")
    return path


def need(found, *names):
    missing = [name for name in names if not found[name]]
    if missing:
        raise ValueError("Missing installed tools for " + ARCH + ": " + ", ".join(missing))


def environment(found, scratch):
    # VS Setup uses the machine's installation registry under ProgramData.
    roaming, local_data = (Path(scratch) / "AppData" / name for name in ("Roaming", "Local"))
    for directory in (roaming, local_data):
        directory.mkdir(parents=True)
    env = dict(SystemRoot=str(WINDOWS), WINDIR=str(WINDOWS), ProgramFiles=str(PF), ProgramW6432=str(PF),
               ProgramData=str(COMMON), ALLUSERSPROFILE=str(COMMON),
               SystemDrive=WINDOWS.drive, ComSpec=str(WINDOWS / "System32/cmd.exe"),
               TEMP=scratch, TMP=scratch, HOME=scratch, USERPROFILE=scratch, APPDATA=str(roaming),
               LOCALAPPDATA=str(local_data), MSBUILDDISABLENODEREUSE="1", VSCMD_SKIP_SENDTELEMETRY="1")
    env["ProgramFiles(x86)"] = str(X86)
    paths = [WINDOWS / "System32", WINDOWS]
    vc, sdk, kits = found["vc"], found["sdk"], found["kits"]
    if vc and sdk:
        paths += [found["compiler"].parent, found["msbuild"].parent, kits / "bin" / sdk / ARCH]
        inc = [vc / "include"] + [kits / "Include" / sdk / p for p in ("ucrt", "shared", "um", "winrt")]
        lib = [vc / "lib" / ARCH] + [kits / "Lib" / sdk / p / ARCH for p in ("ucrt", "um")]
        env.update(INCLUDE=";".join(map(str, inc)), LIB=";".join(map(str, lib)))
    env["PATH"] = ";".join(map(str, paths))
    return env


def generator(found, env):
    data = subprocess.check_output([found["cmake"], "-E", "capabilities"], env=env)
    for item in json.loads(data)["generators"]:
        match = re.fullmatch(r"Visual Studio (\d+) (\d+)", item["name"])
        if match and found["vs"].parent.name in match.groups():
            return item["name"]
    raise ValueError("This CMake does not advertise the installed Visual Studio generator")


def check_cache(path, found, env, config):
    cache = local((path / "CMakeCache.txt").relative_to(ROOT))
    entries = {}
    with cache.open(encoding="utf-8") as stream:
        for line in stream:
            if not line.startswith(("#", "//")) and ":" in line and "=" in line:
                entries[line.split(":", 1)[0]] = line.rstrip().split("=", 1)[1]
    source = Path(entries.get("CMAKE_HOME_DIRECTORY", ""))
    if not source.is_relative_to(ROOT) or source.resolve(strict=True) != source:
        raise ValueError("Build tree has no verified project in this workspace")
    expected = {"CMAKE_COMMAND": found["cmake"], "CMAKE_CACHEFILE_DIR": path}
    if entries.get("CMAKE_GENERATOR") == "Ninja":
        need(found, "ninja")
        expected["CMAKE_MAKE_PROGRAM"] = found["ninja"]
        if entries.get("CMAKE_BUILD_TYPE") != config:
            raise ValueError("Mismatched single-configuration build")
    else:
        if entries.get("CMAKE_GENERATOR") != generator(found, env) or entries.get("CMAKE_GENERATOR_PLATFORM") != PLATFORM:
            raise ValueError("Unexpected CMake generator or platform")
        expected["CMAKE_GENERATOR_INSTANCE"] = found["vs"]
    for key, value in expected.items():
        if Path(entries.get(key, "")) != value:
            raise ValueError("Unexpected build tree setting: " + key)


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("action", choices=("probe", "configure", "build", "test", "tests", "msbuild", "format-check", "syntax", "tidy"))
    parser.add_argument("path", nargs="?")
    parser.add_argument("--build-dir")
    parser.add_argument("--generator", choices=("vs", "ninja"))
    parser.add_argument("--config", choices=("Debug", "Release"), default="Release")
    args = parser.parse_args()
    action = args.action
    found = inventory(check_clang=action in ("probe", "syntax"))
    if action == "probe":
        print(json.dumps(found, default=str, indent=2))
        return 0
    if not args.path or (action != "configure" and (args.build_dir or args.generator)):
        parser.error("Supply the project input. Generator and build-dir apply only to configure")
    path = local(args.path)
    config = args.config
    with tempfile.TemporaryDirectory(prefix="cpp-check-") as temp:
        env = environment(found, temp)
        if action in ("format-check", "syntax", "tidy"):
            if not path.is_file() or path.suffix.lower() not in {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp"}:
                parser.error("Expected C or C++ source")
            if action == "format-check":
                need(found, "clangFormat")
                cmd = [found["clangFormat"], "--dry-run", "--Werror", path]
            elif action == "tidy":
                need(found, "clangTidy", "compiler", "sdk")
                cmd = [found["clangTidy"], "--config={}", "--checks=-*,modernize-use-nullptr,readability-redundant-*",
                       path, "--", "-x", "c++", "-std=c++20"]
            else:
                need(found, "clang", "compiler", "sdk")
                cmd = [found["clang"], "--no-default-config", "-fsyntax-only", "-x", "c++", "-std=c++20"]
                if found["llvmPackage"]:
                    cmd += ["-resource-dir", found["llvmPackage"] / "lib/clang/23"]
                cmd.append(path)
        elif action == "msbuild":
            need(found, "msbuild", "sdk")
            if not path.is_file() or path.suffix.lower() not in {".vcxproj", ".sln", ".slnx"}:
                parser.error("Expected a Visual Studio C++ project or solution")
            cmd = [found["msbuild"], path, "-noAutoResponse", "-t:Build", "-nr:false",
                   "-p:Configuration=" + config, "-p:Platform=" + PLATFORM]
        else:
            need(found, "cmake", "compiler", "sdk")
            if action == "configure":
                if not args.build_dir or not local(path.relative_to(ROOT) / "CMakeLists.txt").is_file():
                    parser.error("Specify a CMake project and --build-dir")
                build = local(args.build_dir, new=True)
                if build == path or (build.exists() and any(build.iterdir())):
                    raise ValueError("Use a separate empty build directory")
                cmd = [found["cmake"], "-S", path, "-B", build, "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"]
                if args.generator == "ninja":
                    need(found, "ninja")
                    cmd += ["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={found['ninja']}", f"-DCMAKE_BUILD_TYPE={config}",
                            f"-DCMAKE_C_COMPILER={found['compiler']}", f"-DCMAKE_CXX_COMPILER={found['compiler']}"]
                else:
                    cmd += ["-G", generator(found, env), "-A", PLATFORM,
                            f"-DCMAKE_GENERATOR_INSTANCE:PATH={found['vs'].as_posix()}"]
            else:
                check_cache(path, found, env, config)
                if action == "build":
                    cmd = [found["cmake"], "--build", path, "--config", config]
                else:
                    need(found, "ctest")
                    cmd = [found["ctest"], "--test-dir", path, "-C", config]
                    cmd += ["--show-only=json-v1"] if action == "tests" else ["--no-tests=error", "--output-on-failure"]
        return subprocess.run(cmd, env=env, stdin=subprocess.DEVNULL, check=False).returncode


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        sys.exit(f"C++ check: {exc}")
