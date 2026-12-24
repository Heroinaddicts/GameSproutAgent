"""Read-only Windows inventory, then explicit preparation via the owning tools."""
import argparse
import ctypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import sysconfig
import tempfile
if sys.version_info < (3, 11):
    raise SystemExit("Use CPython 3.11+ (3.14+ with LLVM); pass -Python with its absolute path")
import tomllib


HERE = Path(__file__).absolute().parent
APP = HERE.parents[1]
ROOT = APP.parent
FOUNDATION = ROOT / "Foundation"
WORKSPACE = ROOT / "codex_source/codex-rs"
HOST = {"win-arm64": "arm64", "win-amd64": "x64"}.get(sysconfig.get_platform())


def load(path):
    spec = importlib.util.spec_from_file_location("codex_deployment", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


codex = load(HERE.parent / "Codex/deploy.py")
tools = codex.build_tools
platform_tools = load(HERE / "platform_tools.py")
packages = load(HERE / "deploy.py")
helper = load(HERE.parent / "Skills/dotnet-engineering/scripts/host_tools.py")


def absolute(value):
    path = Path(value)
    if (not path.is_absolute() or ".." in path.parts or len(path.drive) != 2
            or any(part.endswith((" ", ".")) or ":" in part for part in path.parts[1:])
            or re.search(r"[;\r\n]|\$[<(]", value) or path.resolve() != path):
        raise argparse.ArgumentTypeError(f"Expected a direct local absolute path: {path}")
    for item in (*reversed(path.parents), path):
        try:
            info = item.lstat()
        except FileNotFoundError:
            break
        if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise argparse.ArgumentTypeError(f"Redirected path: {item}")
    return path


def options():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--mode", choices=("check", "prepare", "build"), default="check")
    parser.add_argument("--androidjarsha256")
    parser.add_argument("--foundation-sha256")
    parser.add_argument("--foundation-hash-only", action="store_true")
    parser.add_argument("--arch", type=str.lower, default=HOST, choices=("arm64", "x64"))
    for flag in ("fetch", "with-llvm", "with-debug-sdk"):
        parser.add_argument("--" + flag, action="store_true")
    for flag in ("packages", "builddir", "releasepackage", "testcodexalternate", "git", "cmake", "qt", "visualstudio",
                 "platformroot", "androidjar", "ninja",
                 "foundationdeps", "reasource", "backendsource", "rusttoolchain", "cargohome", "cargoconfig"):
        parser.add_argument("--" + flag, type=absolute)
    a = parser.parse_args()
    if not HOST or os.name != "nt":
        parser.error("Use 64-bit CPython on Windows ARM64 or x64")
    if a.foundation_hash_only and a.mode != "check":
        parser.error("FoundationHashOnly is read-only")
    if a.foundation_sha256 and not re.fullmatch(r"[0-9a-fA-F]{64}", a.foundation_sha256):
        parser.error("FoundationSha256 requires a trusted 64-digit hex digest")
    if a.mode == "check" and a.fetch:
        parser.error("Check cannot fetch")
    if a.with_llvm and a.arch != "arm64":
        parser.error("Bundled LLVM is only available for ARM64")
    if a.releasepackage and any((a.rusttoolchain, a.cargohome, a.cargoconfig)):
        parser.error("Select either -ReleasePackage or Rust source build options")
    a.packages = a.packages or ROOT / "build-tools"
    a.builddir = a.builddir or APP / "build"
    a.bootstrap = a.fetch and not a.foundationdeps and not a.foundation_sha256
    a.foundationdeps = a.foundationdeps or a.packages / "agent-foundation/deps"
    a.bootstrap = a.bootstrap and not os.path.lexists(a.foundationdeps)
    # The complete ARM64 distribution includes the matching LLVM payload.
    a.with_llvm = a.arch == "arm64"
    a.cargo_home = a.cargohome or a.packages / "rust/cargo"
    a.platformroot = a.platformroot or a.packages / "agent-platform" / a.arch
    a.programs = {}
    if bool(a.androidjar) != bool(a.androidjarsha256) or (a.androidjarsha256 and
            not re.fullmatch(r"[0-9a-fA-F]{64}", a.androidjarsha256)):
        parser.error("Supply both -AndroidJar and -AndroidJarSha256 from a trusted Android platform release")
    a.runtime = ROOT / "runtime/agent-tools"
    a.engineering = a.packages / "agent-engineering" / a.arch
    a.target = codex.WINDOWS_TARGETS[codex.PE_MACHINES[a.arch]]
    a.platform = "ARM64" if a.arch == "arm64" else "x64"
    a.host = a.builddir / "bin/Release/AgentApp.exe"
    a.sdk = a.builddir / "_foundation/sdk"
    return a


def controlled_env(git):
    # Build children never inherit shell tool overrides, Git refs or Cargo flags.
    system = ctypes.create_unicode_buffer(32768)
    if not 0 < ctypes.windll.kernel32.GetSystemDirectoryW(system, len(system)) < len(system):
        raise OSError("Cannot find Windows system directory")
    system = Path(system.value)
    env = tools._environment(git or system / "cmd.exe")
    common = ctypes.create_unicode_buffer(32768)
    if ctypes.windll.shell32.SHGetFolderPathW(None, 35, None, 0, common):
        raise OSError("Cannot find Windows common application data")
    env.update(ProgramData=common.value, ALLUSERSPROFILE=common.value, SystemDrive=system.drive,
               PROCESSOR_ARCHITECTURE="ARM64" if HOST == "arm64" else "AMD64")
    for key, folder in zip(("ProgramFiles", "ProgramFiles(x86)"), tools._program_files()):
        if folder:
            env[key] = str(folder)
    env.update(PYTHONUTF8="1", VCPKG_DISABLE_METRICS="1", DOTNET_CLI_TELEMETRY_OPTOUT="1")
    return env


def run(command, env, *, cwd=ROOT, capture=False):
    proc = subprocess.run(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE if capture else None, stderr=subprocess.STDOUT if capture else None,
                          encoding="utf-8", errors="replace", check=False)
    if proc.returncode:
        raise ValueError(proc.stdout.strip() if capture and proc.stdout else f"{command[0]} exited {proc.returncode}")
    return (proc.stdout or "").strip()


def script(path, *args):
    return [sys.executable, "-I", "-S", "-B", HERE.parent / path, *args]


def git_tools(a):
    tools.setup(a, ROOT)
    a.git = tools._executable("git")
    return a.git


def architecture(a):
    machine = ctypes.create_string_buffer(64)
    ctypes.windll.kernel32.GetNativeSystemInfo(machine)
    native = {12: "arm64", 9: "x64"}.get(int.from_bytes(machine.raw[:2], "little"))
    if native != HOST or native != a.arch:
        raise ValueError(f"Use matching Windows, Python and target architectures (Windows={native}, Python={HOST}, target={a.arch})")
    return f"native {HOST}, matching CPython and Qt target"


def sources(a):
    problems = []
    for name in ("Foundation", "codex_source"):
        try:
            module = ROOT / name
            record = tools.git(ROOT, "ls-tree", "HEAD", "--", name).split()
            if (len(record) != 4 or record[:2] != ["160000", "commit"] or record[3] != name
                    or not (module / ".git").exists() or Path(tools.git(module, "rev-parse", "--show-toplevel")) != module
                    or tools.git(module, "rev-parse", "HEAD") != record[2]):
                raise ValueError("uninitialized or different commit")
            changes = tools.git(module, "status", "--porcelain", "--ignore-submodules=none")
            if changes:
                raise ValueError(f"{len(changes.splitlines())} local changes under isolated Git settings; preserve your work and check checkout line endings")
        except (OSError, ValueError, subprocess.CalledProcessError) as error:
            problems.append(f"{name}: {error}")
    state = tools.git(ROOT, "submodule", "status", "--recursive")
    problems.extend(line for line in state.splitlines() if line.lstrip().startswith(("-", "+", "U")))
    if not state or problems:
        raise ValueError("; ".join(problems) + f'\n  Check "{a.git}" submodule update --init --recursive')
    return state


def visual_studio(a, env):
    candidates = []
    for base in tools._program_files():
        if not base:
            continue
        where = base / "Microsoft Visual Studio/Installer/vswhere.exe"
        if where.is_file():
            result = run([where, "-all", "-products", "*", "-version", "[18.0,19.0)",
                          "-utf8", "-property", "installationPath"], env, capture=True)
            candidates += [Path(p) for p in result.splitlines() if Path(p).is_absolute()]
    if a.visualstudio:
        if a.visualstudio not in candidates:
            raise ValueError(f"Not a registered Visual Studio 2026 installation: {a.visualstudio}")
        candidates = [a.visualstudio]
    for vs in candidates:
        compiler = tools.windows_compiler(vs, HOST, a.arch)
        if compiler and (vs / "MSBuild/Current/Bin/MSBuild.exe").is_file():
            redist = vs / "VC/Redist/MSVC"
            if not any((p.parent / "msvcp140.dll").is_file() for p in
                       redist.glob(f"*/{a.arch}/Microsoft.VC*.CRT/vcruntime140.dll")):
                continue
            a.visualstudio = vs
            return compiler
    raise ValueError(f"Install VS 2026 Desktop development with C++, MSBuild, MSVC and CRT {HOST} -> {a.arch}")


def windows_sdk(a):
    kits = tools._machine_directory(r"SOFTWARE\Microsoft\Windows Kits\Installed Roots", "KitsRoot10")
    if kits:
        versions = [v for v in (kits / "Lib").glob("10.*") if re.fullmatch(r"10\.\d+\.\d+\.\d+", v.name)]
        for lib in sorted(versions, key=lambda p: tuple(map(int, p.name.split("."))), reverse=True):
            if tools.windows_sdk(kits, lib.name, HOST, a.arch):
                a.kits = kits
                a.sdk_version = lib.name
                return lib
    raise ValueError(f"Install Windows SDK headers, resource compiler and {a.arch} libraries")


def cmake(a, env):
    candidates = [p / "CMake/bin/cmake.exe" for p in tools._program_files() if p]
    if a.visualstudio:
        candidates.append(a.visualstudio / "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe")
    for exe in ([a.cmake] if a.cmake else candidates):
        if not (exe.is_file() and exe.with_name("ctest.exe").is_file()):
            continue
        info = json.loads(run([exe, "-E", "capabilities"], env, capture=True))
        if any(g["name"] == "Visual Studio 18 2026" for g in info["generators"]):
            a.cmake = exe
            return f"{exe} ({info['version']['string']})"
    raise ValueError("Install CMake/CTest with the Visual Studio 18 2026 generator, or set -CMake")


def qt(a, env):
    root = Path(env["SystemRoot"]).anchor
    flavor = "msvc*_arm64" if a.arch == "arm64" else "msvc*_64"
    candidates = sorted((Path(root) / "Qt").glob(f"6.*/{flavor}"),
                        key=lambda p: [int(n) for n in re.findall(r"\d+", p.parent.name)], reverse=True)
    for prefix in ([a.qt] if a.qt else candidates):
        if not all((prefix / name).is_file() for name in ("lib/cmake/Qt6/Qt6Config.cmake",
                    "lib/cmake/Qt6Widgets/Qt6WidgetsConfig.cmake", "lib/cmake/Qt6Concurrent/Qt6ConcurrentConfig.cmake",
                    "lib/cmake/Qt6Network/Qt6NetworkConfig.cmake",
                    "lib/cmake/Qt6Core/Qt6CoreConfig.cmake", "lib/cmake/Qt6Gui/Qt6GuiConfig.cmake",
                    "bin/windeployqt.exe", "bin/moc.exe",
                    "bin/uic.exe", "bin/rcc.exe", "plugins/platforms/qoffscreen.dll", "plugins/platforms/qwindows.dll")):
            continue
        machine = codex.PE_MACHINES[a.arch]
        for name in ("bin/Qt6Core.dll", "bin/Qt6Gui.dll", "bin/Qt6Widgets.dll", "bin/Qt6Concurrent.dll",
                     "bin/Qt6Network.dll", "plugins/platforms/qoffscreen.dll", "plugins/platforms/qwindows.dll"):
            codex.digest(prefix / name, machine)
        a.qt = prefix
        return prefix
    raise ValueError(f"Set -Qt to the Qt 6 MSVC {a.arch} Widgets/Concurrent/Network prefix including host tools, DLLs and platform plugins")


def foundation_digest(prefix, pin, triplet):
    # Portable build-machine attestation. A digest must be obtained separately
    # from the sender of the prebuilt triplet, never from the imported tree.
    sha = hashlib.sha256(f"{pin}\0{triplet}\0".encode("ascii"))

    def visit(folder):
        codex.ordinary(folder, directory=True)
        for path in sorted(folder.iterdir(), key=lambda p: p.name):
            name = path.relative_to(prefix).as_posix().encode("utf-8")
            if path.is_dir():
                sha.update(b"D" + name + b"\0")
                visit(path)
            else:
                codex.ordinary(path)
                with path.open("rb") as stream:
                    sha.update(b"F" + name + b"\0" + hashlib.file_digest(stream, "sha256").digest())
    visit(prefix)
    return sha.hexdigest()


def foundation(a):
    text = (FOUNDATION / "FoundationThirdLibrary.cmake").read_text(encoding="utf-8-sig")
    pin_match = re.search(r'\bFOUNDATION_VCPKG_COMMIT\s+"([0-9a-f]{40})"', text)
    if not pin_match:
        raise ValueError("Cannot determine the pinned Foundation vcpkg revision")
    pin = pin_match[1]
    vcpkg = a.foundationdeps / "vcpkg"
    triplet = a.arch + "-windows"
    prefix = absolute(str(vcpkg / "installed" / triplet))
    if a.foundation_sha256 or a.foundation_hash_only:
        if not all((prefix / part).is_dir() for part in ("include", "lib", "bin", "share")):
            raise ValueError(f"Missing Foundation prefix: {prefix}")
        value = foundation_digest(prefix, pin, triplet)
        if a.foundation_sha256 and value != a.foundation_sha256.lower():
            raise ValueError("Foundation offline source digest mismatch")
        return value
    if not os.path.lexists(vcpkg):
        if a.bootstrap:
            return f"Foundation will prepare vcpkg {pin} in {vcpkg}"
        raise ValueError(f"Need pinned vcpkg {pin} in {vcpkg}; supply verified dependencies or use -Fetch with a fresh cache")
    if not (vcpkg / ".git").exists() or tools.git(vcpkg, "rev-parse", "HEAD") != pin or tools.git(
            vcpkg, "status", "--porcelain", "--untracked-files=no"):
        raise ValueError(f"Expected clean vcpkg at {pin} or -FoundationSha256 for a verified offline prefix; refusing to reset {vcpkg}")
    if not all((prefix / path).is_dir() for path in ("include", "lib", "bin", "share")):
        raise ValueError(f"Missing preinstalled Foundation dependencies: {prefix}")
    status = (vcpkg / "installed/vcpkg/status").read_text(encoding="utf-8")
    installed = {p["Package"] for block in status.split("\n\n")
                 if (p := dict(re.findall(r"^([\w-]+): (.+)$", block, re.M)))
                 and p.get("Status") == "install ok installed" and p.get("Architecture") == triplet and "Package" in p}
    ports = re.search(r"FoundationInstallThirdParty\(\s+([\w\s-]+)\)", text)
    if not ports:
        raise ValueError("Cannot determine Foundation's required ports")
    required = ports[1].split()
    if missing := set(required) - installed:
        raise ValueError(f"Missing vcpkg ports for {triplet}: {', '.join(sorted(missing))}")
    return f"{prefix} ({pin})"


def runtime_package(a, path):
    package = codex.verify(path, codex.PE_MACHINES[a.arch])
    if not codex.matches(package.data, codex.pinned_sha(), True, a.target):
        raise ValueError(f"Expected a complete Release matching the locked Codex commit and target: {path}")
    return package


def alternate(a):
    a.alternate = runtime_package(a, a.testcodexalternate)
    return a.testcodexalternate


def verify_selection(a, package, runtime):
    if hasattr(a, "primary") and a.primary != package:
        detail = ("different executable bytes" if a.primary.data["files"] != package.data["files"]
                  else "same executable bytes, different manifest")
        print(f"[DIFFERENT] -ReleasePackage is not installed ({detail}). Using the verified existing "
              f"Codex at {runtime}. To deploy the selected package, use a fresh -BuildDir.", flush=True)
    if hasattr(a, "alternate") and a.alternate.data["files"] == package.data["files"]:
        raise ValueError("The alternate Codex package must have different executable bytes from the selected runtime")
    return runtime


def release(a, env):
    if a.releasepackage:
        a.primary = runtime_package(a, a.releasepackage)
        return f"verified candidate {a.releasepackage} ({a.target}), Rust build not required"
    with (WORKSPACE / "rust-toolchain.toml").open("rb") as stream:
        channel = tomllib.load(stream)["toolchain"]["channel"]
    host = codex.WINDOWS_TARGETS[codex.PE_MACHINES[HOST]]
    if not re.fullmatch(r"\d+\.\d+\.\d+", channel):
        raise ValueError("Expected a pinned rust-toolchain.toml version")
    a.rusttoolchain = a.rusttoolchain or a.packages / "rust/toolchain"
    if not (a.rusttoolchain / "lib/rustlib" / host / "lib").is_dir():
        raise ValueError(f"Set -RustToolchain to the actual {channel}-{host} toolchain root or use -ReleasePackage")
    a.cargo = a.rusttoolchain / "bin/cargo.exe"
    a.rustc = a.rusttoolchain / "bin/rustc.exe"
    for program in (a.rustc, a.cargo):
        codex.digest(program, codex.PE_MACHINES[HOST])
        info = run([program, "-vV"], env, capture=True)
        if (f"host: {host}" not in info.splitlines() or
                (program == a.rustc and f"release: {channel}" not in info.splitlines()) or
                (program == a.cargo and not info.startswith("cargo " + channel.rsplit(".", 1)[0] + "."))):
            raise ValueError(f"Expected Rust {channel} for {host}: {program}")
    library = a.rusttoolchain / "lib/rustlib" / a.target / "lib"
    if not any(library.glob("std-*.rlib")) and not any(library.glob("libstd-*.rlib")):
        raise ValueError(f"Missing Rust {channel} standard library for {a.target}")
    tools.setup(a, ROOT)
    codex.check_build_options(WORKSPACE, a.cargoconfig)
    if not a.fetch and not a.cargoconfig and not (a.cargo_home / "registry").is_dir():
        raise ValueError("Supply a prepared -CargoHome, an offline -CargoConfig or -ReleasePackage")
    return f"Rust {channel} ({host} -> {a.target}) in {a.rusttoolchain}"


def clang_cl(a):
    folders = (p for p in (ROOT / "build-tools").glob("llvm-*/bin")
               if re.fullmatch(r"llvm-\d+\.\d+\.\d+", p.parent.name))
    paths = sorted(folders, key=lambda p: tuple(map(int, p.parent.name[5:].split("."))), reverse=True)
    paths.extend(base / "LLVM/bin" for base in tools._program_files() if base)
    if a.visualstudio:
        paths.append(a.visualstudio / "VC/Tools/Llvm" / HOST / "bin")
    for path in paths:
        if (path / "clang-cl.exe").is_file():
            return path / "clang-cl.exe"
    raise ValueError("ARM64 source build needs clang-cl in a controlled LLVM or Visual Studio installation")


def managed_folders(a, create=False):
    for folder in (a.builddir / "_prepare", a.sdk.parent):
        absolute(str(folder))
        marker = folder / ".agentapp-setup"
        expected = f"{ROOT}\n{a.arch}\n{folder.name}\n".encode()
        if not os.path.lexists(folder):
            if create:
                folder.mkdir(parents=True, exist_ok=False)
                with marker.open("xb") as stream:
                    stream.write(expected)
            continue
        if not os.path.lexists(marker) or codex.ordinary(marker).st_nlink != 1 or marker.read_bytes() != expected:
            raise ValueError(f"Refusing to overwrite an unowned setup directory: {folder}")
        pending = [folder]
        while pending:
            for child in pending.pop().iterdir():
                info = child.lstat()
                if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                    raise ValueError(f"Redirected setup entry: {child}")
                if stat.S_ISDIR(info.st_mode):
                    # Only the SDK and object directories are reused. Never
                    # enter a previous child profile (Windows creates shell
                    # junctions there). Each invocation gets a fresh one.
                    if folder == a.sdk.parent:
                        pending.append(child)
                elif not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                    raise ValueError(f"Unexpected linked setup file: {child}")


def destinations(a):
    if ROOT not in a.builddir.parents or a.builddir == APP:
        raise ValueError("-BuildDir must be a dedicated directory inside this checkout for REA runtime discovery")
    for path in (a.builddir, a.engineering, a.runtime, a.platformroot, a.foundationdeps / "vcpkg", a.cargo_home, a.host,
                 a.builddir / "Launcher/engineering/Release/installed.json", a.builddir / "codex-release-target",
                 a.builddir / "CMakeFiles", a.builddir / "CMakeCache.txt", a.host.parent / "codex-runtime",
                 a.builddir / "rea/Release", a.host.parent / "AgentReaMcp", a.host.parent / "AgentReaService.exe",
                 a.host.parent / "EngineeringTools"):
        absolute(str(path))
    if any(a.builddir.is_relative_to(path) for path in
           (ROOT / "runtime", FOUNDATION, WORKSPACE.parent, a.engineering, a.platformroot, a.foundationdeps, a.cargo_home)):
        raise ValueError("Use a dedicated build directory outside runtimes, dependencies and submodules")
    managed_folders(a)
    for folder in a.host.parents:
        if folder == ROOT:
            break
        if os.path.lexists(folder / "runtime"):
            raise ValueError(f"Shadowing runtime directory between app and checkout: {folder}")
    for folder, source in [(a.builddir, APP), *((a.sdk.parent / c, FOUNDATION) for c in ("Release", "Debug"))]:
        cache = folder / "CMakeCache.txt"
        if cache.is_file():
            codex.ordinary(cache)
            values = dict(re.findall(r"^(\w+):\w+=(.*)$", cache.read_text(encoding="utf-8"), re.M))
            if (Path(values.get("CMAKE_HOME_DIRECTORY", "")) != source or values.get("CMAKE_GENERATOR_PLATFORM") != a.platform
                    or values.get("CMAKE_GENERATOR") != "Visual Studio 18 2026"
                    or values.get("AGENTAPP_BIN_DIR") or values.get("CMAKE_TOOLCHAIN_FILE")):
                raise ValueError(f"Build cache has another source, output or toolchain. Choose a new -BuildDir: {cache}")
        elif folder.exists() and any(folder.iterdir()):
            # The default solution directory may contain other, independent build trees.
            if (folder != a.builddir or (folder / "CMakeFiles").exists()
                    or (folder / "bin").exists() and not (folder / "_prepare/.agentapp-setup").is_file()):
                raise ValueError(f"Unrecognized existing build tree: {folder}")
    return f"{a.builddir} (Release; target {a.platform})"


def package_steps(a, install=False):
    for label, tool, cache, source in (
        ("REA", "install.py", a.packages / "rea" / a.arch, a.reasource),
        ("Windows backend", "windows_backend.py", a.packages / "rea-windows", a.backendsource),
    ):
        args = ["--from-runtime", source] if source else ["--packages", cache]
        if not source and a.fetch:
            args.append("--fetch")
        yield label, script("REA/" + tool, "--arch", a.arch, *args, "--install" if install else "--check-packages")
    if not install:
        yield "Engineering", script("Toolchains/deploy.py", "--arch", a.arch, "--packages", a.engineering,
                                    "--fetch" if a.fetch else "--check-packages",
                                    *(["--with-llvm"] if a.with_llvm else []))


def skill_tools(a, env, prepare):
    return platform_tools.catalog(a, packages, helper, codex, run, env, load(HERE.parent / "REA/install.py").ROOT,
                                  load(HERE.parent / "REA/windows_backend.py").ROOT, prepare)


def installed(a, env, check):
    for name, file in (("REA", "install.py"), ("Windows backend", "windows_backend.py")):
        destination = load(HERE.parent / "REA" / file).ROOT
        if os.path.lexists(destination):
            check(name + " installation", lambda: run(script("REA/" + file, "--verify", "--arch", a.arch),
                                                      env, capture=True))
        else:
            print(f"[PENDING] {name} not installed; run Prepare")
    runtime = a.host.parent / "codex-runtime"
    built = os.path.lexists(a.host)
    header = a.builddir / "Launcher/codex/Release/CodexManifest.h"
    if not built:
        print("[PENDING] Release host not built; run Build to verify its embedded Codex identity")
    if built or os.path.lexists(runtime) or os.path.lexists(header):
        def check_runtime():
            package = runtime_package(a, runtime)
            if built:
                codex.digest(a.host, codex.PE_MACHINES[a.arch])
                # The production host performs this check before loading any
                # plugins, GUI, settings or application data.
                run([a.host, "--verify-codex-runtime"], env, cwd=a.host.parent, capture=True)
            codex.ordinary(absolute(str(header)))
            expected = f'#define AGENTAPP_CODEX_MANIFEST_SHA256 "{package.manifest_sha256}"\n'
            if header.read_bytes() != expected.encode("ascii"):
                raise ValueError("Codex installation differs from the CMake build record")
            verify_selection(a, package, runtime)
            return runtime
        check("Codex installation", check_runtime)
    else:
        print("[PENDING] Codex not deployed; run Prepare")
    if built or os.path.lexists(a.host.parent / "AgentReaService.exe") or os.path.lexists(a.host.parent / "AgentReaMcp"):
        def verify_rea_service():
            service = a.host.parent / "AgentReaService.exe"
            codex.digest(service, codex.PE_MACHINES[a.arch])
            run([sys.executable, "-I", "-S", "-B", APP / "CMake/StageRea.py", "--verify",
                 "--bin", a.host.parent, "--build", a.builddir / "rea/Release"], env, capture=True)
            if built:
                host = a.host.read_bytes()
                for path in (service, a.host.parent / "AgentReaMcp/server.mjs"):
                    if codex.digest(path).encode("ascii") not in host:
                        raise ValueError(f"Release host was not linked with the current digest for {path.name}")
            return service
        check("REA service and MCP", verify_rea_service)
    else:
        print("[PENDING] REA service not deployed; run Build")
    if built or (a.host.parent / "AgentSkills").exists():
        def verify_skills():
            if not {"dotnet", "compiler", "rc", "cmake"}.issubset(a.programs):
                raise ValueError("Cannot verify skill deployment until the preflight errors above are resolved")
            stamp = a.builddir / "Modules/CodexAdapterModule/skills/Release/AgentSkillsManifest.h"
            record = a.builddir / "_prepare" / (skill_tools(a, env, False) + ".json")
            return run(script("Skills/deploy.py", "--verify", "--app", a.host, "--stamp", stamp,
                              "--tools", record), env, capture=True)
        check("Skill deployment", verify_skills)
    else:
        print("[PENDING] Skills not deployed; run Prepare")
    stamp = a.builddir / "Launcher/engineering/Release/installed.json"
    if built or os.path.lexists(a.host.parent / "EngineeringTools") or os.path.lexists(stamp):
        flags = ["--stamp", stamp]
        if a.with_llvm:
            flags.append("--with-llvm")
        check("Engineering installation", lambda: run(script("Toolchains/deploy.py", "--verify", "--arch", a.arch,
               "--packages", a.engineering, "--app", a.host, *flags), env, capture=True))
    else:
        print("[PENDING] Engineering tools not deployed; run Prepare")


def build_environment(a, env, build_home):
    for name, relative in (("USERPROFILE", "home"), ("LOCALAPPDATA", "home/AppData/Local"),
                           ("APPDATA", "home/AppData/Roaming"), ("TEMP", "tmp"), ("TMP", "tmp")):
        path = build_home / relative
        path.mkdir(parents=True, exist_ok=True)
        env[name] = str(path)
    system = Path(env["SystemRoot"]) / "System32"
    env["PATH"] = os.pathsep.join([env["PATH"], str(a.cmake.parent), str(Path(sys.executable).parent),
                                   str(system / "WindowsPowerShell/v1.0")])
    env["CMAKE_BUILD_PARALLEL_LEVEL"] = str(min(os.cpu_count() or 1, 12))
    # Every MSBuild worker must exit before its private TEMP is removed.
    # The environment flag also covers CMake's compiler probes and sub-builds.
    env["MSBUILDDISABLENODEREUSE"] = "1"


def prepare(a, env):
    managed_folders(a, create=True)
    with tempfile.TemporaryDirectory(prefix="run-", dir=a.builddir / "_prepare") as scratch:
        build_environment(a, env, Path(scratch))
        build(a, env)


def build(a, env):
    for _, command in package_steps(a, install=True):
        run(command, env)
    skill_hash = skill_tools(a, env, True)
    common = [f"-DCMAKE_GENERATOR_INSTANCE:STRING={a.visualstudio.as_posix()}",
              f"-DCMAKE_SYSTEM_VERSION:STRING={a.sdk_version}", "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
              "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF"]
    for config in ["Release", *(["Debug"] if a.with_debug_sdk else [])]:
        folder = a.sdk.parent / config
        destination = a.sdk if config == "Release" else a.sdk / config
        install = a.bootstrap and config == "Release"
        if install:
            absolute(str(a.foundationdeps))
            a.foundationdeps.mkdir(parents=True, exist_ok=False)
        run([a.cmake, "-S", FOUNDATION, "-B", folder, "-G", "Visual Studio 18 2026", "-A", a.platform, *common,
             f"-DGIT_EXECUTABLE:FILEPATH={a.git.as_posix()}", f"-DFOUNDATION_BIN_DIR:PATH={destination.as_posix()}",
             f"-DFOUNDATION_DEPS_DIR:PATH={a.foundationdeps.as_posix()}",
             f"-DFOUNDATION_VCPKG_ROOT:PATH={a.foundationdeps.as_posix()}/vcpkg",
             f"-DVCPKG_TARGET_TRIPLET:STRING={a.arch}-windows",
             "-DFOUNDATION_AUTO_INSTALL_THIRD_PARTY:BOOL=" + ("ON" if install else "OFF")], env)
        if install:
            run([a.cmake, "-S", FOUNDATION, "-B", folder, "-DFOUNDATION_AUTO_INSTALL_THIRD_PARTY:BOOL=OFF"], env)
        run([a.cmake, "--build", folder, "--config", config, "--target", "Foundation", "--parallel",
             "--", "/nodeReuse:false"], env)
        codex.digest(destination / "Foundation.dll", codex.PE_MACHINES[a.arch])
        for file in ("Foundation.lib", f"Utils/{config.lower()}/FoundationUtils.lib"):
            codex.ordinary(destination / file)
    source_options = {"git": a.git, "release-package": a.releasepackage, "cargo-home": a.cargo_home,
                      "cargo-config": a.cargoconfig, "cargo": getattr(a, "cargo", None),
                      "rustc": getattr(a, "rustc", None), "target-dir": a.builddir / "codex-release-target"}
    # Allow the one explicit online source build without leaving the generated
    # solution permanently online. All ordinary builds use the offline target.
    if a.fetch and not a.releasepackage:
        flags = [arg for key, path in source_options.items() if path and key != "target-dir"
                 for arg in ("--" + key, path)]
        run(script("Codex/deploy.py", "--config", "Release", "--arch", a.arch, "--app", a.host,
                   "--ensure-release", source_options["target-dir"], "--visual-studio", a.visualstudio,
                   "--windows-sdk-version", a.sdk_version, "--cmake", a.cmake, *flags), env)
    variables = [f"-DAGENTAPP_CODEX_{key.upper().replace('-', '_')}={path.as_posix() if path else ''}"
                 for key, path in source_options.items()]
    variables.append(f"-DAGENTAPP_SKILL_TOOLS_SHA256:STRING={skill_hash}")
    variables.append(f"-DAGENTAPP_TEST_CODEX_ALTERNATE:STRING={a.testcodexalternate.as_posix() if a.testcodexalternate else ''}")
    run([a.cmake, "--preset", f"windows-{a.arch}", "-B", a.builddir, *common, *variables,
         f"-DCMAKE_PREFIX_PATH:PATH={a.qt.as_posix()}", f"-DQt6_DIR:PATH={a.qt.as_posix()}/lib/cmake/Qt6",
         f"-DFOUNDATION_BIN_DIR:PATH={a.sdk.as_posix()}", f"-DAGENTAPP_FOUNDATION_DEBUG_BIN_DIR:PATH={a.sdk.as_posix()}/Debug",
         f"-DPython3_EXECUTABLE:FILEPATH={Path(sys.executable).as_posix()}",
         f"-DAGENTAPP_ENGINEERING_PACKAGES:STRING={a.engineering.as_posix()}"], env, cwd=APP)
    targets = ["--target", "AgentAppCodexRelease", "AgentAppEngineeringTools", "AgentAppSkills"] if a.mode == "prepare" else []
    run([a.cmake, "--build", a.builddir, "--config", "Release", *targets, "--parallel", "--", "/nodeReuse:false"], env)
    runtime = a.host.parent / "codex-runtime"
    verify_selection(a, runtime_package(a, runtime), runtime)
    print(f"Ready: {a.builddir} (Visual Studio 2026, {a.platform} Release)")


def main():
    a = options()
    if a.foundation_hash_only:
        print(foundation(a))
        return
    errors = []

    def check(name, callback):
        try:
            result = callback()
        except (OSError, ValueError, ImportError, KeyError, subprocess.SubprocessError, argparse.ArgumentTypeError) as error:
            errors.append(name)
            print(f"[FAIL] {name}: {error}", flush=True)
        else:
            print(f"[OK] {name}: {result}", flush=True)

    print(f"AgentApp Windows {a.arch} {a.mode}: {'explicit fetch' if a.fetch else 'offline'}", flush=True)
    print(f"[OK] Python: {sys.executable} {sys.version.split()[0]} ({HOST})")
    check("Architecture", lambda: architecture(a))
    check("Git", lambda: git_tools(a))
    env = controlled_env(a.git if "Git" not in errors else None)
    check("Recursive submodules", lambda: sources(a))
    check("Visual Studio", lambda: visual_studio(a, env))
    check("Windows SDK", lambda: windows_sdk(a))
    check("CMake", lambda: cmake(a, env))
    check("Qt", lambda: qt(a, env))
    if not {"Visual Studio", "Windows SDK", "CMake"}.intersection(errors):
        check("C++ engineering", lambda: platform_tools.desktop(a, env, tools, absolute))
    check("Build tree", lambda: destinations(a))
    check("Foundation", lambda: foundation(a))
    check("Codex", lambda: release(a, env))
    if a.testcodexalternate:
        check("Codex alternate", lambda: alternate(a))
        if (hasattr(a, "primary") and hasattr(a, "alternate") and "Build tree" not in errors
                and not os.path.lexists(a.host.parent / "codex-runtime")):
            check("Codex executable comparison", lambda: verify_selection(a, a.primary, a.releasepackage))
    if not a.releasepackage and a.arch == "arm64":
        check("Cargo ARM64 compiler", lambda: clang_cl(a))
    if a.with_llvm:
        check("LLVM requires Python 3.14+ with compression.zstd", lambda: __import__("compression.zstd").__name__)
    check("Android boot class path", lambda: platform_tools.android(a, packages))
    if not errors or a.mode == "check":
        check("Platform archives", lambda: platform_tools.inputs(a, packages))
        check(".NET SDK, packs and ILDasm", lambda: platform_tools.dotnet(
            a, load(HERE / "dotnet_distribution.py"), codex, absolute))
    if not (errors and a.fetch):
        for label, command in package_steps(a):
            check(label + " source", lambda: run(command, env, capture=True))
    if a.mode == "check" and "Build tree" not in errors:
        installed(a, env, check)
    if errors:
        raise SystemExit(f"Setup stopped ({len(errors)} checks): {', '.join(errors)}")
    if a.mode != "check":
        prepare(a, env)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, argparse.ArgumentTypeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"Windows preparation failed: {error}") from error
