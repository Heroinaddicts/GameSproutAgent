"""Offline checks for the installed asset skill, with a synthetic local project."""
import argparse
import base64
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


def check(app, work):
    script = app.parent / "AgentSkills/asset-engineering/scripts/asset.py"
    dxc = app.parent / "EngineeringTools/dxc/bin"
    project = work / "project"
    scene = project / "模型"
    scene.mkdir(parents=True)

    def run(expected, *args, source=script):
        result = subprocess.run([sys.executable, "-I", "-B", "-S", source, *args], cwd=project,
                                env=dict(os.environ, TEMP=str(work), TMP=str(work)),
                                stdin=subprocess.DEVNULL, capture_output=True, timeout=45)
        if result.returncode != expected:
            raise AssertionError((args, result.returncode, result.stdout[:900], result.stderr[:500]))
        value = json.loads(result.stdout)
        if expected:
            assert not value["ok"] and value["diagnostic"]
        elif args[0] != "probe":
            assert value["ok"]
        return value

    assert Path(run(0, "probe")["dxc"]) == dxc / "dxc.exe"
    (project / "color.hlsl").write_bytes(b"float4 main(): SV_Target {return float4(0,1,0,1);}")
    assert run(0, "color.hlsl", "--stage", "ps")["bytes"] > 0
    # No SDK, PATH or other architecture fallback for a damaged package.
    isolated = work / "AgentSkills/asset-engineering/scripts/asset.py"
    isolated.parent.mkdir(parents=True)
    shutil.copyfile(script, isolated)
    folder = work / "EngineeringTools/dxc/bin"
    shutil.copytree(dxc, folder)
    (folder / "dxil.dll").unlink()
    assert run(0, "probe", source=isolated)["dxc"] is None
    shutil.copyfile(dxc / "dxil.dll", folder / "dxil.dll")
    with (folder / "dxcompiler.dll").open("r+b") as binary:
        binary.seek(60)
        binary.seek(struct.unpack("<I", binary.read(4))[0] + 4)
        binary.write(struct.pack("<H", 0x14C))
    assert run(0, "probe", source=isolated)["dxc"] is None

    data = scene / "mesh data.bin"
    data.write_bytes(bytes(12))
    (scene / "图.png").write_bytes(base64.b64decode(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="))
    (project / "outside.bin").write_bytes(bytes(12))
    reference = {"uri": "./mesh%20data.bin", "byteLength": 12}
    doc = {"asset": {"version": "2.0"}, "buffers": [reference], "images": [{"uri": "%E5%9B%BE.png"}]}

    def validate(expected, glb=False):
        body = json.dumps(doc).encode()
        if glb:
            body += b" " * (-len(body) % 4)
            body = struct.pack("<4sIII4s", b"glTF", 2, len(body) + 20, len(body), b"JSON") + body
        name = "scene.glb" if glb else "scene.gltf"
        (scene / name).write_bytes(body)
        return run(expected, "模型/" + name)

    for binary in (False, True):
        report = validate(0, binary)
        assert report["externalResourcesLoaded"] and report["externalResourceCount"] == 2
    image = scene / "图.png"
    original = image.read_bytes()
    image.write_bytes(bytes(256))
    validate(1)
    image.unlink()
    validate(1, True)
    image.write_bytes(original)
    reference["byteLength"] = 8
    validate(1)
    reference["byteLength"] = 12
    reference["uri"] = "missing.bin"
    validate(1, True)
    for uri in ("../outside.bin", "%2e%2e/outside.bin", "https://invalid.invalid/data.bin",
                "file:///outside.bin", "C:/outside.bin", "\\\\server\\file.bin", "private-key.bin",
                "mesh.bin?download", "mesh%2Fdata.bin", "mesh.bin:stream.bin", "%252e%252e/outside.bin"):
        reference["uri"] = uri
        validate(2)
    (scene / "linked.bin").hardlink_to(data)
    reference["uri"] = "linked.bin"
    validate(2)
    print("Validated project-local glTF/GLB resources and packaged DXC")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    args.scratch.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
        check(args.app.resolve(), Path(tmp).resolve())
