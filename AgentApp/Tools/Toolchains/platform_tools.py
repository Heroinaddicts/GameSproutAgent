"""Build only pinned platform tools. The resulting paths become part of AgentSkills' signed input."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
import zipfile


# Same upstream releases and source bytes as Foundation's locked vcpkg ports.
SHADERS = {
    "shaderc": ("shaderc-2026.2.tar.gz", "google/shaderc/tar.gz/v2026.2",
                "f924178e75e3293082481b25ed64d5e48a795b479dac3bd3c83d23070855df42"),
    "glslang": ("glslang-16.3.0.tar.gz", "KhronosGroup/glslang/tar.gz/16.3.0",
                "efff5a15258dce1ca2d323bf64c974f5fca03778174615dbc30c8d36db645bf5"),
    "spirv-tools": ("spirv-tools-1.4.350.1.tar.gz", "KhronosGroup/SPIRV-Tools/tar.gz/vulkan-sdk-1.4.350.1",
                    "6f7b9b9eed9a7aa485918466ea604b4edc7969d94e96c0c13ae266f4ec120f31"),
    "spirv-headers": ("spirv-headers-1.4.350.1.tar.gz", "KhronosGroup/SPIRV-Headers/tar.gz/vulkan-sdk-1.4.350.1",
                      "9e6d5c78878172d2b810e97f3a74ecbbb14b4ad52b07384ce915fbbeb226d610"),
}
AAPT = "aapt2-9.5.3-16666295-windows.jar"
AAPT_HASH = "0cca28660dd8f8ac75c28023c14e929392e6d094ddac1564945d6ceca8fc6df8"
AAPT_URL = "https://dl.google.com/dl/android/maven2/com/android/tools/build/aapt2/9.5.3-16666295/" + AAPT
AOSP = "https://android.googlesource.com/platform/prebuilts/sdk/+/3af7c93524be6f51e092b87b17f009f13ee98b43/"
ANDROID = {
    "android-35.jar": ("35/public/android.jar", "ee568219aa3754977207a8fd849fdbf3a299658dd26dd0907d39ca830587f8aa"),
    "AOSP-NOTICE": ("NOTICE", "29714c52481af51064f56bca49bfbbec4d1004eadfc82415fc35bd200bee4e3c"),
}
FLAGS = ["-DSHADERC_SKIP_TESTS=ON", "-DSHADERC_SKIP_EXAMPLES=ON", "-DSHADERC_SKIP_INSTALL=OFF",
         "-DSHADERC_ENABLE_WERROR_COMPILE=OFF", "-DSHADERC_ENABLE_SHARED_CRT=OFF",
         "-DSPIRV_SKIP_TESTS=ON", "-DSPIRV_SKIP_EXECUTABLES=OFF", "-DENABLE_GLSLANG_BINARIES=OFF",
         "-DCMAKE_SKIP_INSTALL_RULES=ON", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"]


def inputs(a, packages):
    if a.fetch:
        packages.prepare_directory(a.platformroot)
    errors = []
    archives = [(AAPT, AAPT_URL, AAPT_HASH)]
    archives.extend((name, "https://codeload.github.com/" + url, sha) for name, url, sha in SHADERS.values())
    for name, url, sha in archives:
        path = a.platformroot / name
        try:
            if not os.path.lexists(path) and a.fetch:
                packages.fetch(path, url, sha)
            with packages.checked_archive(path, sha):
                pass
        except (ValueError, OSError) as exc:
            errors.append(str(exc))
    if errors:
        raise ValueError("\n".join(errors))
    return f"{len(archives)} verified archives in {a.platformroot}"


def android(a, packages):
    # No license acceptance, SDK Manager or user profile. Require the actual
    # Android boot class path, never the desktop JDK or partial API stub JAR.
    if a.androidjar:
        a.androidjarsha256 = a.androidjarsha256.lower()
    else:
        a.androidjar = a.platformroot / "android-35.jar"
        a.androidjarsha256 = ANDROID[a.androidjar.name][1]
        for name, (path, sha) in ANDROID.items():
            if not os.path.lexists(a.platformroot / name):
                raise ValueError(f"Supply your authorized Android SDK API 35 {name} in {a.platformroot}, or "
                                 f"specify -AndroidJar and -AndroidJarSha256. No terms accepted. Source: {AOSP}{path}")
            if name != a.androidjar.name:
                with packages.checked_archive(a.platformroot / name, sha):
                    pass
    with packages.checked_archive(a.androidjar, a.androidjarsha256) as stream:
        if not zipfile.is_zipfile(stream):
            raise ValueError("Invalid Android platform archive")
        with zipfile.ZipFile(stream) as archive:
            required = {"java/lang/Object.class", "android/view/View.class", "android/os/ProfilingManager.class",
                        "resources.arsc", "AndroidManifest.xml"}
            if not required.issubset(archive.namelist()) or archive.testzip():
                raise ValueError("Supply a complete Android platform android.jar (API 35+)")
    return a.androidjar


def desktop(a, env, tools, absolute):
    compiler = tools.windows_compiler(a.visualstudio, a.arch, a.arch)
    arch = "arm64" if a.arch == "arm64" else "amd64"
    vc = a.visualstudio / "VC/Tools/Llvm" / a.arch / "bin"
    vs_tools = a.visualstudio / "Common7/IDE/CommonExtensions/Microsoft/CMake"
    a.ninja = a.ninja or vs_tools / "Ninja/ninja.exe"
    programs = dict(compiler=compiler / "cl.exe", linker=compiler / "link.exe", ninja=a.ninja,
                    msbuild=a.visualstudio / "MSBuild/Current/Bin" / arch / "MSBuild.exe",
                    rc=a.kits / "bin" / a.sdk_version / a.arch / "rc.exe",
                    cmake=a.cmake, ctest=a.cmake.with_name("ctest.exe"), python=Path(sys.executable),
                    image=Path(env["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe")
    if a.arch == "x64":
        programs.update(clang=vc / "clang.exe", clangCl=vc / "clang-cl.exe",
                        clangFormat=vc / "clang-format.exe", clangTidy=vc / "clang-tidy.exe")
    for name, path in programs.items():
        if not absolute(str(path)).is_file():
            raise ValueError(f"Missing {name}: {path}")
    a.programs.update(programs)
    return f"{len(programs)} selected tools, {a.ninja}"


def dotnet(a, distribution, codex, absolute):
    selected = distribution.prepare_dotnet(a.platformroot, a.arch, a.fetch, a.mode != "check",
                                           root=a.runtime / (a.arch + "-net"))
    if selected is None:
        if a.mode != "check" or a.host.is_file():
            raise ValueError("Missing .NET installation. Run Prepare")
        return "Verified source only. Installation pending Prepare"
    root, ildasm = (absolute(str(path)) for path in selected)
    codex.digest(ildasm, codex.PE_MACHINES[a.arch])
    a.programs["ildasm"] = ildasm
    codex.digest(root / "dotnet.exe", codex.PE_MACHINES[a.arch])
    sdk = root / "sdk" / distribution.SDK
    for folder, expected in (("shared/Microsoft.NETCore.App", "10.*/coreclr.dll"),
                             ("packs/Microsoft.NETCore.App.Ref", "8.*/ref/net8.0/System.Runtime.dll"),
                             ("packs/NETStandard.Library.Ref", "*/ref/netstandard2.1/netstandard.dll")):
        if not any(p.is_file() for p in (root / folder).glob(expected)):
            raise ValueError(f"Missing .NET runtime or targeting pack: {folder}/{expected}")
    programs = dict(dotnet=root / "dotnet.exe", sdk=sdk / "MSBuild.dll", roslyn=sdk / "Roslyn/bincore/csc.dll",
                    nuget=sdk / "NuGet.CommandLine.XPlat.dll", vstest=sdk / "vstest.console.dll")
    for path in programs.values():
        if not absolute(str(path)).is_file():
            raise ValueError(f"Incomplete .NET SDK: {path}")
    a.programs.update(programs)
    return sdk


def extract_shader_sources(a, packages, scratch):
    source = scratch / "src"
    for name, (filename, _, sha) in SHADERS.items():
        target = source if name == "shaderc" else source / "third_party" / name
        with packages.checked_archive(a.platformroot / filename, sha) as data:
            with tarfile.open(fileobj=data, mode="r:gz") as archive:
                entries = archive.getmembers()
                if not all(m.isfile() or m.isdir() for m in entries):
                    raise ValueError("Unexpected shader source archive member")
                archive.extractall(scratch, filter="data")
                top, = {m.name.split("/", 1)[0] for m in entries}
                (scratch / top).rename(target)
    return source


def shaders(a, packages, stage, scratch, run, env):
    source = extract_shader_sources(a, packages, scratch)
    build = scratch / "obj"
    run([a.cmake, "-S", source, "-B", build, "-G", "Visual Studio 18 2026", "-A", a.platform,
         f"-DCMAKE_GENERATOR_INSTANCE:STRING={a.visualstudio.as_posix()}",
         f"-DCMAKE_SYSTEM_VERSION={a.sdk_version}", f"-DPython_EXECUTABLE:FILEPATH={Path(sys.executable).as_posix()}",
         f"-DPython3_EXECUTABLE:FILEPATH={Path(sys.executable).as_posix()}", *FLAGS], env, cwd=scratch)
    run([a.cmake, "--build", build, "--config", "Release", "--target", "glslc_exe", "spirv-val", "--parallel", "5",
         "--", "/nodeReuse:false", "/p:UseMultiToolTask=true", "/p:EnforceProcessCountAcrossBuilds=true", "/p:CL_MPCount=8"],
        env, cwd=scratch)
    for tool in ("glslc.exe", "spirv-val.exe"):
        program, = build.rglob(tool)
        shutil.copyfile(program, stage / tool)
    for component in SHADERS:
        folder = source if component == "shaderc" else source / "third_party" / component
        for license_file in folder.glob("LICENSE*"):
            path = stage / (component + "-" + license_file.name)
            if license_file.is_dir():
                shutil.copytree(license_file, path)
            else:
                shutil.copyfile(license_file, path)


def platform(a, packages, helper, run, env, prepare):
    base = a.runtime
    if prepare:
        packages.prepare_directory(base)
    # Component identity includes the actual compiler, target and SDK. A new
    # toolchain gets a fresh, side-by-side tree; no prior files are replaced.
    pinned = {k: helper.digest(a.programs[k]) for k in ("compiler", "linker", "cmake", "python", "rc")}
    key = hashlib.sha256(json.dumps([SHADERS, FLAGS, AAPT_HASH, ANDROID, a.arch, a.sdk_version, pinned],
                                    sort_keys=True).encode()).hexdigest()
    destination = base / ("platform-" + key[:16])
    stamp = destination.with_suffix(".sha256")
    if os.path.lexists(destination) or os.path.lexists(stamp):
        packages.direct(stamp)
        packages.direct(destination, directory=True)
        if not (stamp.is_file() and destination.is_dir() and stamp.read_text(encoding="ascii") == helper.tree_digest(destination)):
            raise ValueError("Changed platform tools or missing receipt. Preserve the installation and prepare a clean checkout")
    elif prepare:
        with tempfile.TemporaryDirectory(dir=base, prefix="p-") as scratch:
            work = Path(scratch)
            stage = work / "dist"
            stage.mkdir()
            shaders(a, packages, stage, work, run, env)
            with packages.checked_archive(a.platformroot / AAPT, AAPT_HASH) as data:
                with zipfile.ZipFile(data) as archive:
                    for name in ("aapt2.exe", "NOTICE"):
                        (stage / name).write_bytes(archive.read(name))
            digest = helper.tree_digest(stage)
            stage.rename(destination)
            with stamp.open("x", encoding="ascii") as receipt:
                receipt.write(digest)
    else:
        raise ValueError("No matching platform tools. Run Prepare")
    return destination


def catalog(a, packages, helper, codex, run, env, rea, backend, prepare):
    folder = platform(a, packages, helper, run, env, prepare)
    programs = dict(a.programs, node=rea / "node.exe", javac=backend / "jdk/bin/javac.exe",
                    aapt2=folder / "aapt2.exe", glslc=folder / "glslc.exe")
    programs["spirv-val"] = folder / "spirv-val.exe"
    programs["android.jar"] = a.androidjar
    for name in ("glslc", "spirv-val"):
        codex.digest(programs[name], codex.PE_MACHINES[a.arch])
    if (helper.digest(programs["aapt2"]) != "dbe077d10e4b386ba4b08d692885b883320f6409f724498d8087b884b97ee1f5"
            or helper.digest(a.androidjar) != a.androidjarsha256):
        raise ValueError("Unexpected Android reference package")
    groups = [{"path": str(folder), "members": ["aapt2", "glslc", "spirv-val"], "sha256": helper.tree_digest(folder)}]
    dotnet = programs["dotnet"].parent
    # SDK binaries, runtime libraries and targeting assemblies must still
    # match the distribution verified by Setup, not just their file names.
    for root, members in ((dotnet / "host", ["dotnet"]),
                          (dotnet / "shared/Microsoft.NETCore.App", ["dotnet"]),
                          (dotnet / "packs", ["sdk"]),
                          (backend / "jdk", ["javac"])):
        groups.append(dict(path=str(root), members=members, sha256=helper.tree_digest(root)))
    files = {key: dict(path=str(path), sha256=helper.digest(path)) for key, path in programs.items()}
    content = json.dumps({"arch": a.arch, "files": files, "groups": groups}, sort_keys=True).encode()
    fingerprint = hashlib.sha256(content).hexdigest()
    record = a.builddir / "_prepare" / (fingerprint + ".json")
    if os.path.lexists(record):
        packages.direct(record)
        if record.read_bytes() != content:
            raise ValueError("Changed Windows tool selection record")
    elif prepare:
        with record.open("xb") as stream:
            stream.write(content)
    else:
        raise ValueError("Missing Windows tool selection record. Run Prepare")
    return fingerprint
