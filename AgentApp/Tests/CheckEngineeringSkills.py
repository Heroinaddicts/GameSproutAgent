"""Verify packaged skill bytes, startup discovery inputs and local dependency probes."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import time

from DesktopFixture import ENGINEERING_SKILLS


def package(app, stamp, folder):
    deploy = Path(__file__).resolve().parents[1] / "Tools/Skills/deploy.py"

    def verify(host, header, valid):
        result = subprocess.run([sys.executable, "-I", "-B", deploy, "--verify", "--app", host, "--stamp", header],
                                capture_output=True, stdin=subprocess.DEVNULL, cwd=folder, timeout=10)
        assert result.returncode == (0 if valid else 1), (host, result.stderr[-600:])

    verify(app, stamp, True)
    base = app.parent / "AgentSkills"
    manifest = (base / "manifest.json").read_bytes()
    assert hashlib.sha256(manifest).hexdigest().encode() in stamp.read_bytes()
    assert {path.name for path in base.iterdir() if path.is_dir()} == ENGINEERING_SKILLS
    for name in ENGINEERING_SKILLS:
        assert f"name: {name}" in (base / name / "SKILL.md").read_text(encoding="utf-8").splitlines()
    files = json.loads(manifest)["files"]
    registry = runpy.run_path(str(deploy))["SKILLS"]
    assert registry.keys() == ENGINEERING_SKILLS
    scripts = {f"{skill}/scripts/{name}" for skill, names in registry.items() for name in names}
    assert "dotnet-engineering/scripts/ReaRuntime.def" in scripts
    assert files.keys() == scripts | {f"{skill}/SKILL.md" for skill in registry}
    for skill, names in registry.items():
        assert {p.name for p in (base / skill / "scripts").iterdir()} == set(names)
    for relative in files:
        assert files[relative] == hashlib.sha256((base / relative).read_bytes()).hexdigest()
    # Only the disposable copy is modified. Recomputing a manifest beside a
    # modified script must not satisfy the verifier or change the build anchor.
    host = folder / app.name
    header = Path(shutil.copy2(stamp, folder / stamp.name))
    shadow = shutil.copytree(base, folder / "AgentSkills")
    verify(host, header, True)
    if os.name == "nt":
        changed = json.loads(manifest)
        changed["toolchain"]["files"]["python"]["path"] = str(folder / "python.exe")
        (shadow / "manifest.json").write_text(json.dumps(changed, sort_keys=True), encoding="utf-8")
        verify(host, header, False)
        (shadow / "manifest.json").write_bytes(manifest)
    for relative in sorted(scripts):
        script = shadow / relative
        before = script.read_bytes()
        script.unlink()
        verify(host, header, False)
        script.write_bytes(before + b"\n")
        changed = json.loads(manifest)
        changed["files"][relative] = hashlib.sha256(script.read_bytes()).hexdigest()
        (shadow / "manifest.json").write_text(json.dumps(changed, sort_keys=True), encoding="utf-8")
        verify(host, header, False)
        assert script.read_bytes() == before + b"\n" and header.read_bytes() == stamp.read_bytes()
        script.write_bytes(before)
        (shadow / "manifest.json").write_bytes(manifest)
        verify(host, header, True)
    unexpected = shadow / "dotnet-engineering/scripts/extra.py"
    unexpected.write_text("raise AssertionError", encoding="ascii")
    verify(host, header, False)
    unexpected.unlink()
    extra = shadow / "unexpected"
    extra.mkdir()
    (extra / "SKILL.md").write_text("unlisted", encoding="ascii")
    verify(host, header, False)
    (extra / "SKILL.md").unlink()
    extra.rmdir()
    verify(host, header, True)
    return shadow


def native_inputs(base, copy, work, env):
    """Exercise the packaged Windows producer without starting a native analysis job."""
    from ReaInspection import sample
    from ReaManagedChecks import api_sample

    script = Path("dotnet-engineering/scripts/native.py")
    managed, native = api_sample(interop=True), sample()
    files = {work / "Input.dll": managed, work / "Example.dll": native,
             work.parent / "Other.dll": native, work / "Taken.json": b"existing"}
    for path, data in files.items():
        path.write_bytes(data)

    def invoke(skills, *args, available=False, timeout=30):
        proc = subprocess.run([sys.executable, "-I", "-S", "-B", skills / script, *args],
                              cwd=work, env=env, capture_output=True, stdin=subprocess.DEVNULL, timeout=timeout)
        assert proc.returncode == (0 if available else 1) and not proc.stderr, (args[0], proc.returncode)
        body = json.loads(proc.stdout)
        if available:
            assert body == dict(ok=True, installed=True, provider="ghidra", version="12.2", jdk=25, node="x64")
        else:
            assert set(body) == {"ok", "error"} and body["ok"] is False and body["error"]
            assert all(value not in body["error"] for value in (str(work), "Input.dll", "ExampleExport", "Taken.json"))
        return body

    runtime = next(parent / "runtime" for parent in base.parents if (parent / "runtime/rea").is_dir())
    installed = (runtime / "rea-windows").is_dir()
    # Only an installed Windows backend requires hashing the entire pinned tree.
    started = time.monotonic()
    state = invoke(base, "probe", available=installed, timeout=120 if installed else 30)
    print(f"Windows native backend probe took {time.monotonic() - started:.2f}s", flush=True)
    # The shadow must not find the real REA installation in a parent of the CTest tree.
    (copy.parent / "runtime/rea").mkdir(parents=True)
    absent = invoke(copy, "probe")
    request = ("prepare", "Input.dll", "--export", "ExampleExport")
    assert invoke(copy, *request, "--library", "Example.dll", "--output", "Missing.json") == absent
    for library, target in (("../Other.dll", "Denied.json"), ("Example.dll", "../Denied.json"),
                            ("Example.dll", "Taken.json")):
        denial = invoke(base, *request, "--library", library, "--output", target)
        assert denial != absent and denial != state, "A package error masked the workspace check"
    assert all(path.read_bytes() == data for path, data in files.items())
    assert not any(p.exists() for p in (work / "Denied.json", work.parent / "Denied.json", work / "Missing.json"))
    print("Windows native backend", "verified" if installed else "absent and refused", flush=True)


def check_entry_point(skills, folder, work, env):
    # Run the actual PowerShell instructions with a quote, spaces and square
    # brackets in the script path. Paths from the local machine stay out of prompts.
    copy = shutil.copytree(skills, folder / "test ' [skill]" / "AgentSkills")
    manifest = json.loads((copy / "manifest.json").read_bytes())
    files = manifest["toolchain"]["files"]
    script = copy / "web-engineering/scripts/web.py"
    snippets = set()
    for name in ENGINEERING_SKILLS:
        doc = (copy / name / "SKILL.md").read_text(encoding="utf-8")
        assert str(sys.executable).casefold() not in doc.casefold()
        snippets.add(doc[doc.index("$manifest = "):doc.index("& $python ")])
    snippet, = snippets
    code = "$ErrorActionPreference = 'Stop'\n$check = '" + str(script).replace("'", "''") + "'\n"
    code += snippet + "& $python -I -S -B $check probe\nexit $LASTEXITCODE"
    command = [files["image"]["path"], "-NoProfile", "-NonInteractive", "-EncodedCommand",
               base64.b64encode(code.encode("utf-16le")).decode("ascii")]
    result = subprocess.run(command, env=env, cwd=work, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=15)
    assert result.returncode == 0, result.stderr[-400:]
    assert Path(json.loads(result.stdout)["python"]).samefile(sys.executable)
    files["python"]["sha256"] = "0" * 64
    (copy / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    result = subprocess.run(command, env=env, cwd=work, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=15)
    assert result.returncode and not result.stdout


def check_dotnet_dependencies(skills, folder, env):
    """Both the VS deployment target and the skill must reject replaced SDK dependencies."""
    deploy = Path(__file__).resolve().parents[1] / "Tools/Skills/deploy.py"
    record = json.loads((skills / "manifest.json").read_bytes())["toolchain"]
    sdk = Path(record["files"]["dotnet"]["path"]).parent
    groups = {Path(group["path"]): group for group in record["groups"]}
    # Exercise the actual selection mechanism with small disposable directories.
    # Preserve every tool entry and group assignment used by dotnet.py.
    record["groups"] = []
    fixtures = []
    for relative, name, member in (("shared/Microsoft.NETCore.App", "coreclr.dll", "dotnet"),
                                   ("packs", "System.Runtime.dll", "sdk")):
        group = groups[sdk / relative]
        assert member in group["members"]
        path = folder / "sdk-check" / relative / name
        path.parent.mkdir(parents=True)
        path.write_bytes(b"initial")
        digest = hashlib.sha256(name.encode() + b"\0" + hashlib.sha256(path.read_bytes()).digest()).hexdigest()
        record["groups"].append(dict(group, path=str(path.parent), sha256=digest))
        fixtures.append(path)
    data = json.dumps(record, sort_keys=True).encode()
    selection = folder / (hashlib.sha256(data).hexdigest() + ".json")
    selection.write_bytes(data)
    target = folder / "sdk-check"
    stage = [sys.executable, "-I", "-S", "-B", deploy, "--app", target / "AgentApp.exe",
             "--stamp", target / "AgentSkillsManifest.h", "--tools", selection]
    probe = [sys.executable, "-I", "-S", "-B", target / "AgentSkills/dotnet-engineering/scripts/dotnet.py", "probe"]

    def check(command, expected):
        result = subprocess.run(command, env=env, cwd=folder, capture_output=True,
                                stdin=subprocess.DEVNULL, timeout=15)
        assert result.returncode == expected, (command[4], result.returncode, result.stderr[-400:])
        return result

    check(stage, 0)
    check(probe, 0)
    # No ILSpyCmd beside this copy. An intact runtime should reach the
    # package check, without launching any project or loading this input.
    (folder / "Sample.dll").write_bytes(b"fixture")
    (folder / "Sample.csproj").write_text('<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                                         '<TargetFramework>net8.0</TargetFramework></PropertyGroup></Project>')
    export = [*probe[:-1], "reconstruct", "Sample.dll", "--output", "Export"]
    unavailable = check(export, 1)
    assert json.loads(unavailable.stdout)["stage"] == "toolchain"
    for path in fixtures:
        path.write_bytes(b"changed")
        check(stage, 1)
        check(probe, 1)
        rejected = check([*probe[:-1], "verify-build", "Sample.csproj"], 1)
        assert not rejected.stdout and rejected.stderr
        result = check(export, 1)
        if path.name == "coreclr.dll":
            assert not result.stdout and result.stderr
        else:
            # Reference packs are not used by this runtime-only operation.
            assert result.stdout == unavailable.stdout
        path.write_bytes(b"initial")
    assert not (folder / "Export").exists()


def probe(app, folder, copy, require_tools):
    work, home = folder / "project", folder / "home"
    work.mkdir()
    home.mkdir()
    env = {key: val for key, val in os.environ.items() if key.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    env.update({key: str(home) for key in ("TEMP", "TMP", "HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA")})
    # Windows PowerShell needs .EXE in its minimal child environment to
    # recognize a native binary, even when given the absolute file name.
    env.update(PATH=str(work), PATHEXT=".EXE", DOTNET_ROOT=str(work), NODE_PATH=str(work),
               PYTHONPATH=str(work), ANDROID_HOME=str(work), JAVA_HOME=str(work), CMAKE_GENERATOR="unavailable")

    def invoke(root, key, *args, expected=0):
        script = root / (key + "-engineering") / "scripts" / (key + ".py")
        result = subprocess.run([sys.executable, "-I", "-B", "-S", script, *args], env=env, cwd=work,
                                capture_output=True, stdin=subprocess.DEVNULL, timeout=15)
        assert result.returncode == expected, (key, args, result.returncode, result.stderr[-400:], result.stdout[-400:])
        return json.loads(result.stdout)

    base = app.parent / "AgentSkills"
    tools = app.parent / "EngineeringTools"
    check_entry_point(base, folder, work, env)
    check_dotnet_dependencies(base, folder, env)
    inventory = {name: invoke(base, name, "probe") for name in ("dotnet", "cpp", "asset", "web")}
    actual = json.loads((base / "manifest.json").read_bytes())["toolchain"]["files"]
    for name, key in (("dotnet", "dotnet"), ("dotnet", "ildasm"), ("cpp", "compiler"), ("cpp", "linker"),
                      ("cpp", "msbuild"), ("cpp", "ninja"), ("cpp", "cmake"), ("cpp", "ctest"),
                      ("web", "node"), ("web", "javac"), ("web", "aapt2"), ("web", "android.jar"),
                      ("asset", "node"), ("asset", "glslc"), ("asset", "spirv-val"),
                      ("asset", "python"), ("web", "python")):
        file = inventory[name][key]
        assert file and Path(file).is_absolute() and Path(file).is_file() and not Path(file).is_relative_to(work)
        assert Path(file).samefile(actual[key]["path"]), key
        assert hashlib.sha256(Path(file).read_bytes()).hexdigest() == actual[key]["sha256"], key
    assert Path(inventory["web"]["python"]).samefile(sys.executable)
    assert inventory["asset"]["node"] == inventory["web"]["node"]
    for name, key, relative in (
            ("asset", "ffprobe", "ffmpeg/bin/ffprobe.exe"), ("asset", "texdiag", "directxtex/texdiag.exe"),
            ("asset", "dxc", "dxc/bin/dxc.exe"), ("web", "typescript", "typescript/lib/typescript.js"),
            ("web", "wasm-objdump", "wabt/bin/wasm-objdump.exe"), ("web", "wasm2wat", "wabt/bin/wasm2wat.exe"),
            ("asset", "gltf-validator", "gltf-validator/index.js"), ("web", "wasm-validate", "wabt/bin/wasm-validate.exe"),
            ("web", "wat2wasm", "wabt/bin/wat2wasm.exe")):
        detected, target = inventory[name][key], tools / relative
        if require_tools or target.is_file():
            assert detected and target.samefile(detected), (key, detected, target)
        else:
            assert detected is None, key
    # Check the deployed bytes against the consuming skill's pins, independently
    # of the package cache. No Java process is needed for this integrity check.
    platforms = runpy.run_path(str(base / "asset-engineering/scripts/platforms.py"))
    for jar in ("apktool", "jadx"):
        target = tools / jar / (jar + ".jar")
        if require_tools or target.exists():
            with target.open("rb") as stream:
                assert hashlib.file_digest(stream, "sha256").hexdigest() == platforms[jar.upper() + "_SHA256"], jar
    if require_tools:
        assert inventory["dotnet"]["netstandard20Feed"]["ready"]
    for key, relative in (("ilspycmd", "ilspycmd/ilspycmd.dll"),
                          ("apiCompat", "apicompat/Microsoft.DotNet.ApiCompat.Tool.dll")):
        engine = tools / relative
        state = inventory["dotnet"][key]
        if require_tools or engine.is_file():
            assert state["ready"] and engine.samefile(state["path"]), key
        else:
            assert not state["ready"], key
    # The copy has no adjacent toolchain even when the full host has one.
    absent = invoke(copy, "dotnet", "probe")
    assert all(not absent[key]["ready"] for key in ("netstandard20Feed", "ilspycmd", "apiCompat"))
    for name, keys in (("asset", ("texdiag", "dxc")),
                       ("web", ("wasm-validate", "wasm-objdump", "wasm2wat", "wat2wasm", "typescript"))):
        missing = invoke(copy, name, "probe")
        assert all(missing[key] is None for key in keys), name
    (work / "minimal.wasm").write_bytes(b"\0asm\1\0\0\0")
    (work / "model.gltf").write_bytes(b'{"asset":{"version":"2.0"}}')
    for name, args in (("web", ("wasm", "minimal.wasm")), ("asset", ("model.gltf",))):
        missing = invoke(copy, name, *args, expected=2)
        assert missing["ok"] is False and missing["diagnostic"]
    if require_tools or inventory["asset"]["gltf-validator"]:
        assert invoke(base, "asset", "model.gltf")["tool"] == "gltf-validator"
        validator = shutil.copytree(tools / "gltf-validator", copy.parent / "EngineeringTools/gltf-validator")
        library = validator / "gltf_validator.dart.js"
        library.write_bytes(library.read_bytes() + b"\n")
        assert invoke(copy, "asset", "probe")["gltf-validator"] is None
        assert not invoke(copy, "asset", "model.gltf", expected=2)["ok"]
        shutil.copyfile(tools / "gltf-validator/gltf_validator.dart.js", library)
        assert invoke(copy, "asset", "model.gltf")["ok"]
        manifest = (copy / "manifest.json").read_bytes()
        missing = json.loads(manifest)
        missing["toolchain"]["files"]["node"]["path"] = str(work / "unavailable.exe")
        (copy / "manifest.json").write_text(json.dumps(missing), encoding="utf-8")
        assert invoke(copy, "asset", "probe")["node"] is None
        assert not invoke(copy, "asset", "model.gltf", expected=2)["ok"]
        (copy / "manifest.json").write_bytes(manifest)
    else:
        assert not invoke(base, "asset", "model.gltf", expected=2)["ok"]
    (work / "safe.py").write_bytes(b'raise RuntimeError("must not run")')
    assert invoke(base, "web", "python", "safe.py")["tool"] == "CPython"
    native_inputs(base, copy, work, env)
    print("EngineeringTools", "required" if require_tools else "optional", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("app", "stamp", "scratch"):
        parser.add_argument("--" + arg, type=Path, required=True)
    parser.add_argument("--require-tools", action="store_true")
    options = parser.parse_args()
    options.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=options.scratch.resolve(), prefix="skill-check-") as temp:
        root = Path(temp)
        staged = package(options.app, options.stamp, root)
        if os.name == "nt":
            probe(options.app, root, staged, options.require_tools)
