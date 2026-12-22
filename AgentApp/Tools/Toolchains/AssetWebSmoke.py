"""Offline fixture for the packaged asset and Web skills; no project programs run."""
import argparse
import base64
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import wave


def smoke(package, folder):
    for item in ("ffmpeg/bin/ffprobe.exe", "ffmpeg/bin/ffmpeg.exe", "wabt/bin/wasm-validate.exe",
                 "directxtex/texdiag.exe", "directxtex/texconv.exe",
                 "wabt/bin/wasm-objdump.exe", "wabt/bin/wasm2wat.exe",
                 "wabt/bin/wat2wasm.exe"):
        target = folder / "EngineeringTools" / item
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(package / item, target)
    for component in ("dxc", "typescript", "gltf-validator"):
        shutil.copytree(package / component, folder / "EngineeringTools" / component)
    root = folder / "项目 space"
    root.mkdir()
    (folder / "outside.json").write_bytes(b"{}")
    (folder / "outside.js").write_bytes(b"const value = 1;")
    skills = shutil.copytree(package.parent / "AgentSkills", folder / "AgentSkills")
    scripts = {name: skills / (name + "-engineering") / "scripts" / (name + ".py") for name in ("asset", "web")}

    def verify(name, expected, *args):
        p = subprocess.run([sys.executable, "-I", "-B", "-S", scripts[name], *args],
                           cwd=root, stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        if p.returncode != expected:
            raise AssertionError((args, p.returncode, p.stdout[:1500], p.stderr[:1000]))
        result = json.loads(p.stdout)
        if expected:
            assert not result["ok"] and result["diagnostic"]
        elif args[0] != "probe":
            assert result["ok"] and result["tool"]
        print(name, *args, expected, flush=True)
        return result

    for name in scripts:
        probe = verify(name, 0, "probe")
        assert all(probe.values()), probe
    for name, data in {
        "levels.json": b'{"stage":1}', "items.csv": b'a,b\n1,2', "rows.tsv": b'a\tb\n3\t4',
        "dialog.xml": b'<dialog/>', "bad.xml": b'<!DOCTYPE x><x/>', "bad.json": b'{"a":1,"a":2}',
        "bad.csv": b'a,b\n1', "scene.gltf": b'{"asset":{"version":"2.0"}}',
        "bad.gltf": b'{"asset":{"version":"2.0"},"scene":7}',
        "basic.hlsl": b'float4 main() : SV_Target {return float4(1,0,0,1);}',
        "basic.vert": b'#version 450\nvoid main(){gl_Position=vec4(1.0);}',
        "bad.vert": b'#version 450\nvoid main(){ mistake; }',
        "blocked.frag": b'/* block */ #include "other"\n', "bad.spv": b'\0',
        "icon.png": base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII="),
        "bad.png": b'broken', "bad.mp4": b"broken", "bad.dds": b"broken",
        "credentials.json": b"{}", "secrets/example.py": b"pass",
        "app.mjs": b'export const x = 1; throw Error("must not execute")', "broken.js": b'const = 1',
        "view.ts": b'const title: string = "Example";', "broken.ts": b'const a: number = "a";',
        "app.py": b'raise RuntimeError("must not execute")', "broken.py": b'def :',
        "a.wasm": b'\0asm\1\0\0\0', "module.wat": b'(module)', "bad.wasm": b'invalid',
        "Card.java": b'public class Card {}', "Bad.java": b'class Bad { int a = "text"; }',
        "Label.java": b'public class Label { android.view.View label; android.os.ProfilingManager profile; }',
        "Desktop.java": b'class Desktop { java.awt.Frame desktopOnly; }',
        "res/values/invalid.xml": b'<resources><string name="bad name">Invalid</string></resources>',
        "res/values/strings.xml": b'<resources><string name="ok">OK</string></resources>',
    }.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    (root / "mesh.bin").write_bytes(bytes(12))
    for name, uri, length in (("external", "mesh.bin", 12), ("missing", "absent.bin", 12),
                              ("length", "mesh.bin", 4), ("escape", "../outside.bin", 12)):
        data = dict(asset={"version": "2.0"}, buffers=[dict(uri=uri, byteLength=length)])
        (root / (name + ".gltf")).write_text(json.dumps(data), encoding="utf-8")
    (folder / "outside.bin").write_bytes(bytes(12))
    body = (root / "scene.gltf").read_bytes()
    body += b" " * (-len(body) % 4)
    (root / "scene.glb").write_bytes(struct.pack("<4sIIII", b"glTF", 2, 20 + len(body), len(body), 0x4E4F534A) + body)
    header = struct.pack("<31I", 124, 0x100F, 2, 2, 8, 0, 0, *([0] * 11), 32, 0x41, 0, 32,
                         0xFF0000, 0xFF00, 0xFF, 0xFF000000, 0x1000, 0, 0, 0, 0)
    (root / "texture.dds").write_bytes(b"DDS " + header + bytes(16))
    with wave.open(str(root / "sound.wav"), "wb") as out:
        out.setparams((1, 2, 8000, 0, "NONE", ""))
        out.writeframes(bytes(1600))
    subprocess.run([folder / "EngineeringTools/ffmpeg/bin/ffmpeg.exe", "-nostdin", "-v", "error",
                    "-f", "lavfi", "-i", "color=blue:size=32x32:rate=2", "-i", root / "sound.wav",
                    "-t", "0.1", "-c:v", "mpeg4", "-c:a", "aac", "-movflags", "+faststart", root / "clip.mp4"],
                   env={"SystemRoot": "C:\\Windows", "TEMP": str(folder), "TMP": str(folder)},
                   cwd=folder, check=True, timeout=30)
    before = {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
    for file in ("levels.json", "dialog.xml", "items.csv", "rows.tsv", "basic.vert", "scene.gltf", "scene.glb"):
        verify("asset", 0, file)
    external = verify("asset", 0, "external.gltf")
    assert external["externalResourcesLoaded"] is True and external["externalResourceCount"] == 1
    verify("asset", 1, "missing.gltf")
    verify("asset", 1, "length.gltf")
    verify("asset", 2, "escape.gltf")
    assert (folder / "outside.bin").read_bytes() == bytes(12)
    assert verify("asset", 0, "basic.hlsl", "--stage", "ps")["bytes"] > 0
    assert verify("asset", 0, "icon.png")["width"] == 1
    texture = verify("asset", 0, "texture.dds")
    assert (texture["width"], texture["height"], texture["format"]) == (2, 2, "B8G8R8A8_UNORM")
    assert verify("asset", 0, "sound.wav")["frames"] == 800
    streams = verify("asset", 0, "clip.mp4")["streams"]
    assert {s["codec_type"] for s in streams} == {"audio", "video"}
    for file in ("bad.xml", "bad.json", "bad.csv", "bad.vert", "bad.gltf", "bad.png", "bad.spv", "bad.mp4", "bad.dds"):
        verify("asset", 1, file)
    verify("asset", 2, "blocked.frag")
    verify("asset", 2, "../outside.json")
    verify("web", 2, "js", "../outside.js")
    verify("asset", 2, "credentials.json")
    verify("web", 2, "python", "secrets/example.py")
    for mode, file in (("js", "app.mjs"), ("ts", "view.ts"), ("wasm", "a.wasm"), ("wasm", "module.wat"),
                       ("java", "Card.java"), ("android-java", "Label.java"), ("android-res", "res/values/strings.xml"),
                       ("python", "app.py")):
        verify("web", 0, mode, file)
    for mode, file in (("js", "broken.js"), ("python", "broken.py"), ("java", "Bad.java"), ("android-java", "Desktop.java"),
                       ("android-res", "res/values/invalid.xml"), ("wasm", "bad.wasm")):
        verify("web", 1, mode, file)
    assert "TS2322" in verify("web", 1, "ts", "broken.ts")["diagnostic"]
    (folder / "EngineeringTools").rename(folder / "missing")
    for name, args in (("asset", ["clip.mp4"]), ("asset", ["scene.glb"]), ("asset", ["basic.hlsl", "--stage", "ps"]),
                       ("web", ["wasm", "a.wasm"]), ("web", ["ts", "view.ts"])):
        assert "missing controlled tool" in verify(name, 2, *args)["diagnostic"]
    assert before == {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path, required=True)
    args = parser.parse_args()
    if not args.tools.is_absolute() or args.tools.name != "EngineeringTools":
        parser.error("--tools must be the absolute path to the verified EngineeringTools package")
    with tempfile.TemporaryDirectory(prefix="asset-web-smoke-") as folder:
        smoke(args.tools, Path(folder))
