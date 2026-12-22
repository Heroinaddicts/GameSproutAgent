"""Verify packaged skill bytes, startup discovery inputs and local dependency probes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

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
    # Only the disposable copy is modified. Recomputing a manifest beside a
    # modified script must not satisfy the verifier or change the build anchor.
    host = folder / app.name
    header = Path(shutil.copy2(stamp, folder / stamp.name))
    shadow = shutil.copytree(base, folder / "AgentSkills")
    verify(host, header, True)
    script = shadow / "web-engineering/scripts/web.py"
    before = script.read_bytes()
    script.unlink()
    verify(host, header, False)
    script.write_bytes(before + b"\n")
    changed = json.loads(manifest)
    changed["files"][script.relative_to(shadow).as_posix()] = hashlib.sha256(script.read_bytes()).hexdigest()
    (shadow / "manifest.json").write_text(json.dumps(changed, sort_keys=True), encoding="utf-8")
    verify(host, header, False)
    assert script.read_bytes() == before + b"\n" and header.read_bytes() == stamp.read_bytes()
    script.write_bytes(before)
    (shadow / "manifest.json").write_bytes(manifest)
    extra = shadow / "unexpected"
    extra.mkdir()
    (extra / "SKILL.md").write_text("unlisted", encoding="ascii")
    verify(host, header, False)
    (extra / "SKILL.md").unlink()
    extra.rmdir()
    verify(host, header, True)
    return shadow


def probe(app, folder, copy, require_tools):
    work, home = folder / "project", folder / "home"
    work.mkdir()
    home.mkdir()
    env = {key: val for key, val in os.environ.items() if key.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    env.update({key: str(home) for key in ("TEMP", "TMP", "HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA")})
    env.update(PATH=str(work), DOTNET_ROOT=str(work), NODE_PATH=str(work), CMAKE_GENERATOR="unavailable")

    def invoke(root, key, *args, expected=0):
        script = root / (key + "-engineering") / "scripts" / (key + ".py")
        result = subprocess.run([sys.executable, "-I", "-B", "-S", script, *args], env=env, cwd=work,
                                capture_output=True, stdin=subprocess.DEVNULL, timeout=15)
        assert result.returncode == expected, (key, args, result.returncode, result.stderr[-400:], result.stdout[-400:])
        return json.loads(result.stdout)

    base = app.parent / "AgentSkills"
    tools = app.parent / "EngineeringTools"
    inventory = {name: invoke(base, name, "probe") for name in ("dotnet", "cpp", "asset", "web")}
    for name, key in (("dotnet", "dotnet"), ("cpp", "compiler"), ("asset", "python"), ("web", "python")):
        file = inventory[name][key]
        assert file is None or (Path(file).is_absolute() and Path(file).is_file() and not Path(file).is_relative_to(work))
        print(name, key, file or "not installed", flush=True)
    for name, key, relative in (
            ("asset", "ffprobe", "ffmpeg/bin/ffprobe.exe"), ("asset", "texdiag", "directxtex/texdiag.exe"),
            ("asset", "gltf-validator", "gltf-validator/index.js"), ("web", "wasm-validate", "wabt/bin/wasm-validate.exe"),
            ("web", "wat2wasm", "wabt/bin/wat2wasm.exe")):
        detected, target = inventory[name][key], tools / relative
        if require_tools or target.is_file():
            assert detected and target.samefile(detected), (key, detected, target)
        else:
            assert detected is None, key
    if require_tools:
        assert inventory["dotnet"]["netstandard20Feed"]["ready"]
    # The copy has no adjacent toolchain even when the full host has one.
    assert not invoke(copy, "dotnet", "probe")["netstandard20Feed"]["ready"]
    assert not invoke(copy, "asset", "probe")["texdiag"]
    assert not invoke(copy, "web", "probe")["wasm-validate"]
    (work / "minimal.wasm").write_bytes(b"\0asm\1\0\0\0")
    (work / "model.gltf").write_bytes(b'{"asset":{"version":"2.0"}}')
    for name, args in (("web", ("wasm", "minimal.wasm")), ("asset", ("model.gltf",))):
        missing = invoke(copy, name, *args, expected=2)
        assert missing["ok"] is False and missing["diagnostic"]
    assert invoke(base, "asset", "model.gltf", expected=0 if inventory["asset"]["gltf-validator"]
                  and inventory["asset"]["node"] else 2)["ok"] is bool(
                      inventory["asset"]["gltf-validator"] and inventory["asset"]["node"])
    (work / "safe.py").write_bytes(b'raise RuntimeError("must not run")')
    assert invoke(base, "web", "python", "safe.py")["tool"] == "CPython"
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
