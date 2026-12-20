"""Tool locations and child environments for the Codex deployment CLI."""
import os
from pathlib import Path
import re
import subprocess
import sys


_OPTIONS = ("git", "cargo", "rustc", "cargo-home", "cmake")
_paths = {}


def configure(parser):
    for name in _OPTIONS:
        kind = "directory" if name == "cargo-home" else "executable"
        parser.add_argument("--" + name, type=Path, help=f"absolute {name} {kind} path")


def _invalid(name, path, reason):
    option = "AGENTAPP_CODEX_" + name.upper().replace("-", "_")
    if name == "cmake":
        option = "the CMake generator executable"
    detail = str(path).encode("ascii", "backslashreplace").decode("ascii")
    raise ValueError(f"{name}: {reason}: {detail}. Set --{name} or {option} to an absolute path.")


def setup(args, root):
    # A verified installation or package needs Git, but no Rust installation.
    _paths.clear()
    _paths["tools"] = Path(root) / "build-tools"
    base = _paths["tools"] / "rust"
    for name in _OPTIONS:
        value = getattr(args, name.replace("-", "_"), None)
        if value is not None:
            path = Path(value)
            if not path.is_absolute():
                _invalid(name, path, "expected an absolute path")
            _paths[name] = path
        elif name == "cargo-home":
            _paths[name] = base / "cargo"
        elif name not in ("git", "cmake"):
            _paths[name] = base / "toolchain" / "bin" / (name + (".exe" if os.name == "nt" else ""))


def _machine_directory(key, name):
    import winreg
    for view in (winreg.KEY_WOW64_64KEY, winreg.KEY_WOW64_32KEY):
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, key, 0, winreg.KEY_READ | view) as handle:
                value, kind = winreg.QueryValueEx(handle, name)
                if kind == winreg.REG_SZ and Path(value).is_absolute():
                    return Path(value)
        except OSError:
            continue
    return None


def _program_files():
    key = r"SOFTWARE\Microsoft\Windows\CurrentVersion"
    return [_machine_directory(key, name) for name in ("ProgramFilesDir", "ProgramFilesDir (x86)")]


def _system_git():
    if os.name != "nt":
        return [Path(base) / "git" for base in ("/usr/bin", "/bin", "/usr/local/bin", "/opt/homebrew/bin")]
    roots = [_machine_directory(r"SOFTWARE\GitForWindows", "InstallPath")]
    roots.extend(base / "Git" for base in _program_files() if base)
    return [root / sub / "git.exe" for root in roots if root for sub in ("cmd", "bin")]


def _executable(name):
    if name == "git" and name not in _paths:
        candidates = _system_git()
        for path in candidates:
            if path.is_file() and os.access(path, os.X_OK):
                _paths[name] = path
                break
        else:
            _invalid(name, ", ".join(map(str, candidates)) or "system installation", "Git not found")
    path = _paths[name]
    if not path.is_file() or not os.access(path, os.X_OK) or (os.name == "nt" and path.suffix.lower() != ".exe"):
        _invalid(name, path, "missing or invalid executable")
    return path


def _environment(git_path):
    # Start empty so Git repository selectors, config injection, Cargo profiles,
    # tool wrappers and search paths cannot leak in from VS or the parent shell.
    env = dict(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, GIT_ATTR_NOSYSTEM="1",
               GIT_NO_REPLACE_OBJECTS="1", GIT_TERMINAL_PROMPT="0", LC_ALL="C")
    paths = [git_path.parent]
    if os.name == "nt":
        import ctypes
        buf = ctypes.create_unicode_buffer(32768)
        if not 0 < ctypes.windll.kernel32.GetSystemDirectoryW(buf, len(buf)) < len(buf):
            raise OSError("Cannot locate the Windows system directory")
        system = Path(buf.value)
        env.update(SystemRoot=str(system.parent), WINDIR=str(system.parent), COMSPEC=str(system / "cmd.exe"))
        paths.extend([system, system.parent])
    else:
        paths.extend([Path("/usr/bin"), Path("/bin")])
    env["PATH"] = os.pathsep.join(map(str, paths))
    return env


def git(folder, *args):
    program = _executable("git")
    command = [str(program), "--no-optional-locks", "-c", "core.fsmonitor=false",
               "-c", "core.hooksPath=" + os.devnull, "-C", str(folder), *args]
    return subprocess.check_output(command, env=_environment(program), encoding="utf-8",
                                   stderr=subprocess.PIPE).strip()


def cargo_home():
    path = _paths["cargo-home"]
    if path.exists() and not path.is_dir():
        _invalid("cargo-home", path, "expected a directory")
    return path


def _cargo_temp(home):
    # Only a source build needs writable scratch space. Keep it separate from
    # Cargo's own cache and never fall back to the invoking shell's directories.
    path = home / "agentapp-tmp"
    try:
        path.mkdir(mode=0o700, parents=True, exist_ok=True)
        if path.resolve(strict=True) != home.resolve(strict=True) / path.name:
            _invalid("cargo-home", path, "redirected build temporary directory")
        if not os.access(path, os.W_OK | os.X_OK):
            _invalid("cargo-home", path, "build temporary directory is not writable")
    except OSError as exc:
        _invalid("cargo-home", path, f"cannot prepare build temporary directory ({type(exc).__name__})")
    return str(path)


def _windows_sdk(target, env, paths):
    """Use installed MSVC/SDK tools even outside a Developer Command Prompt."""
    import sysconfig
    host = {"win-arm64": "arm64", "win-amd64": "x64", "win32": "x86"}.get(sysconfig.get_platform())
    if not host:
        raise ValueError(f"Unsupported Windows build host: {sysconfig.get_platform()}")
    arch = {"aarch64": "arm64", "x86_64": "x64", "i686": "x86"}.get((target or "").split("-")[0], host)
    # aws-lc-sys on Windows ARM64 requires clang-cl. Use the project's
    # versioned LLVM installation or a system install, never the caller's PATH.
    llvm = [p for p in _paths["tools"].glob("llvm-*/bin")
            if re.fullmatch(r"llvm-\d+\.\d+\.\d+", p.parent.name) and (p / "clang-cl.exe").is_file()]
    if llvm:
        paths.append(max(llvm, key=lambda p: tuple(map(int, p.parent.name[5:].split(".")))))
    includes, libs = [], []
    for key, base in zip(("ProgramFiles", "ProgramFiles(x86)"), _program_files()):
        if not base:
            continue
        env[key] = str(base)
        paths.extend([base / "CMake/bin", base / "LLVM/bin"])
        if libs:
            continue
        versions = base.glob("Microsoft Visual Studio/*/*/VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt")
        for version in sorted(versions, reverse=True):
            vs = version.parents[3]
            tools = vs / "VC/Tools/MSVC" / version.read_text(encoding="utf-8-sig").strip()
            compiler = tools / "bin" / ("Host" + host) / arch
            if not (compiler / "cl.exe").is_file():
                continue
            cmake = vs / "Common7/IDE/CommonExtensions/Microsoft/CMake"
            paths.extend([compiler, compiler.parent / host, cmake / "Ninja", cmake / "CMake/bin",
                          vs / "VC/Tools/Llvm" / host / "bin"])
            includes.append(tools / "include")
            libs.append(tools / "lib" / arch)
            env.update(VCINSTALLDIR=str(vs / "VC") + "\\", VCToolsInstallDir=str(tools) + "\\")
            break
    kit = _machine_directory(r"SOFTWARE\Microsoft\Windows Kits\Installed Roots", "KitsRoot10")
    if kit and libs:
        for lib in sorted((kit / "Lib").glob("10.*"), reverse=True):
            if not (lib / "um" / arch / "kernel32.lib").is_file() or not (lib / "ucrt" / arch).is_dir():
                continue
            paths.append(kit / "bin" / lib.name / host)
            includes.extend(kit / "Include" / lib.name / part for part in ("ucrt", "shared", "um", "winrt"))
            libs.extend(lib / part / arch for part in ("ucrt", "um"))
            env.update(WindowsSdkDir=str(kit) + "\\", WindowsSDKVersion=lib.name + "\\",
                       UniversalCRTSdkDir=str(kit) + "\\", UCRTVersion=lib.name,
                       INCLUDE=os.pathsep.join(map(str, includes)), LIB=os.pathsep.join(map(str, libs)))
            break


def cargo_command(workspace, sha, target, config, release):
    # deploy.py validates the selected profile/config and passes --target to build.
    # Metadata and compilation must use exactly the same tools and environment.
    cargo, rustc = _executable("cargo"), _executable("rustc")
    env = _environment(_executable("git"))
    home = cargo_home()
    temp = _cargo_temp(home)
    env.update(CARGO_HOME=str(home), RUSTC=str(rustc), STABLE_GIT_COMMIT=sha,
               PYTHON=sys.executable, TEMP=temp, TMP=temp, TMPDIR=temp)
    paths = [rustc.parent, cargo.parent, Path(sys.executable).parent]
    if os.name == "nt":
        _windows_sdk(target, env, paths)
    elif sys.platform == "darwin":
        # Only source builds need the SDK and native dependency tools. The
        # CMake deployment target passes the absolute generator executable.
        for name in ("clang", "clang++", "ar", "make", "xcrun"):
            path = Path("/usr/bin") / name
            if not path.is_file() or not os.access(path, os.X_OK):
                raise ValueError(f"Missing macOS build tool {path}. Check the selected Xcode Command Line Tools.")
        env.update(CC="/usr/bin/clang", CXX="/usr/bin/clang++", AR="/usr/bin/ar")
        if "cmake" in _paths:
            cmake = _executable("cmake")
            env["CMAKE"] = str(cmake)
            paths.append(cmake.parent)
    env["PATH"] = os.pathsep.join([env["PATH"], *dict.fromkeys(str(p) for p in paths if p.is_dir())])
    command = [str(cargo)]
    if config is not None:
        command.extend(["--config", str(Path(config).resolve(strict=True))])
    return command, env
