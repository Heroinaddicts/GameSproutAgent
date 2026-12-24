"""Validate a project asset and its bounded local glTF resources. No project code."""
import argparse
import csv
import io
import json
import os
from pathlib import Path
import re
import stat
import runpy
import struct
import subprocess
import sys
import tempfile
from urllib.parse import unquote
import wave
from xml.parsers import expat

LIMIT = 64 << 20
IMAGES = {".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tif", ".tiff"}
MEDIA = {".mp3", ".ogg", ".flac", ".opus", ".aac", ".m4a", ".mp4", ".mov", ".mkv", ".avi", ".webm"}
GLSL = {".vert", ".frag", ".comp"}
FORMATS = IMAGES | MEDIA | GLSL | {".json", ".csv", ".tsv", ".xml", ".gltf", ".glb", ".wav", ".hlsl", ".spv", ".dds"}


class Invalid(Exception):
    pass


HELPER = Path(__file__).absolute().parents[2] / "dotnet-engineering/scripts/host_tools.py"
HOST = runpy.run_path(str(HELPER)) if HELPER.is_file() else None


def registered(*names):
    try:
        if HOST:
            return HOST["selected"](*names)
    except (ValueError, KeyError, OSError, TypeError):
        pass
    # A detached or altered package has no authority to start external tools.
    return dict.fromkeys(("python", *names))


def installed(base, pattern):
    if os.name != "nt":
        return None
    for item in sorted(base.glob(pattern), reverse=True):
        if item.is_file() and item.resolve() == item:
            return item
    return None


def packaged_dxc(engineering):
    if os.name != "nt" or not engineering:
        return None
    import ctypes
    info = ctypes.create_string_buffer(64)
    ctypes.windll.kernel32.GetNativeSystemInfo(info)
    machine = {12: 0xAA64, 9: 0x8664}.get(struct.unpack_from("<H", info)[0])
    if not machine:
        return None
    folder = engineering / "dxc/bin"
    try:
        for part in (engineering, folder.parent, folder):
            if part.lstat().st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
                return None
        for name in ("dxc.exe", "dxcompiler.dll", "dxil.dll"):
            item = folder / name
            if (not item.is_file() or item.resolve() != item or
                    item.lstat().st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT):
                return None
            with item.open("rb") as binary:
                header = binary.read(64)
                if len(header) != 64 or header[:2] != b"MZ":
                    return None
                binary.seek(struct.unpack_from("<I", header, 60)[0])
                if binary.read(6) != struct.pack("<4sH", b"PE\0\0", machine):
                    return None
    except OSError:
        return None
    return folder / "dxc.exe"


def tools():
    package = Path(__file__).resolve().parents[2]
    engineering = package.parent / "EngineeringTools" if package.name == "AgentSkills" else None
    gltf = installed(engineering, "gltf-validator/index.js") if engineering and HOST else None
    if gltf:
        try:
            # Exact npm archive contents (including the generated Dart library).
            if HOST["tree_digest"](gltf.parent) != "1a2935e078889ecd74291a809f2259cf2f35b3603d82db67258626dae0172f8d":
                gltf = None
        except (OSError, ValueError):
            gltf = None
    return {**registered("glslc", "spirv-val", "node", "image"),
            "dxc": packaged_dxc(engineering),
            "gltf-validator": gltf,
            "texdiag": installed(engineering, "directxtex/texdiag.exe") if engineering else None,
            "texconv": installed(engineering, "directxtex/texconv.exe") if engineering else None,
            "ffprobe": installed(engineering, "ffmpeg/bin/ffprobe.exe") if engineering else None}


def check_name(path, formats):
    if path.anchor or ":" in str(path) or path.suffix.lower() not in formats:
        raise ValueError("expected a supported project-relative asset")
    for part in path.parts:
        if (part.startswith(".") or part.endswith((" ", ".")) or re.search(r'[\x00-\x1f<>"|?*]', part)
                or re.fullmatch(r"(?:con|prn|aux|nul|com[1-9¹²³]|lpt[1-9¹²³])", part.split(".")[0].rstrip(), re.I)
                or re.search(r"(^|[-_.])(secrets?|credentials?|private[-_]?key|tokens?)([-_.]|$)", part, re.I)):
            raise ValueError("invalid or private input path")


def read_asset(path, formats=FORMATS, limit=LIMIT, *, root=None):
    check_name(path, formats)
    current = root or Path.cwd()
    for part in path.parts:
        current /= part
        info = current.lstat()
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ValueError("linked path")
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or current.resolve() != current:
        raise ValueError("expected a standalone asset")
    with current.open("rb") as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise ValueError("asset changed during validation")
        data = stream.read(limit + 1)
        after = os.fstat(stream.fileno())
    if (not os.path.samestat(after, current.lstat()) or after.st_nlink != 1
            or after.st_size != info.st_size or after.st_mtime_ns != info.st_mtime_ns):
        raise ValueError("asset changed during validation")
    if len(data) > limit:
        raise ValueError("asset and resources exceed 64 MiB")
    return data


def distinct(entries):
    if len(entries) != len({key for key, _ in entries}):
        raise Invalid("duplicate JSON key")
    return dict(entries)


def reject(*_):
    raise Invalid("nonstandard JSON constant or prohibited XML DTD")


def data_check(ext, data):
    if ext == ".json":
        doc = json.loads(data, object_pairs_hook=distinct, parse_constant=reject)
        return {"tool": "json", "root": type(doc).__name__}
    if ext == ".xml":
        parser = expat.ParserCreate()
        parser.StartDoctypeDeclHandler = reject
        parser.Parse(data, True)
        return {"tool": "Expat", "lines": parser.CurrentLineNumber}
    if ext in {".csv", ".tsv"}:
        rows = csv.reader(io.StringIO(data.decode("utf-8-sig"), newline=""),
                          delimiter="," if ext == ".csv" else "\t", strict=True)
        width = len(next(rows, []))
        if not width:
            raise Invalid("empty data table")
        count = 1
        for row in rows:
            if len(row) != width:
                raise Invalid(f"line {rows.line_num}: expected {width} fields, got {len(row)}")
            count += 1
        return {"tool": "csv", "rows": count, "columns": width}
    if ext == ".wav":
        with wave.open(io.BytesIO(data), "rb") as wav:
            size = wav.getnchannels() * wav.getsampwidth() * wav.getnframes()
            if not size or size > len(data) or len(wav.readframes(wav.getnframes())) != size:
                raise Invalid("empty or truncated PCM data")
            return {"tool": "wave", "channels": wav.getnchannels(), "frames": wav.getnframes(),
                    "sampleRate": wav.getframerate()}


def gltf_payload(path, data):
    document = data
    if path.suffix.lower() == ".glb":
        if len(data) < 20:
            raise Invalid("truncated GLB")
        magic, version, size, length, kind = struct.unpack_from("<4sIII4s", data)
        if (magic != b"glTF" or version != 2 or size != len(data) or kind != b"JSON"
                or length % 4 or length > size - 20):
            raise Invalid("invalid GLB JSON chunk")
        document = data[20:20 + length]
    scene = json.loads(document.decode("utf-8-sig"), object_pairs_hook=distinct, parse_constant=reject)
    if not isinstance(scene, dict):
        raise Invalid("expected a glTF object")
    resources = {}
    remaining = LIMIT - len(data)
    for section, formats in (("buffers", {".bin"}), ("images", {".png", ".jpg", ".jpeg", ".webp", ".ktx2"})):
        entries = scene.get(section, [])
        if not isinstance(entries, list):
            raise Invalid("invalid glTF " + section)
        for index, entry in enumerate(entries):
            ref = f"{section}[{index}]"
            if not isinstance(entry, dict):
                raise Invalid("invalid glTF " + ref)
            if "uri" not in entry:
                continue  # Embedded GLB buffer or image bufferView.
            uri = entry["uri"]
            if not isinstance(uri, str) or not uri:
                raise Invalid(ref + ": invalid URI")
            if uri.startswith("data:"):
                continue
            if len(uri) > 2048 or re.search(r"%(?![0-9a-f]{2})|%2f|%5c", uri, re.I):
                raise ValueError(ref + ": unsupported URI encoding")
            decoded = unquote(uri, errors="strict")
            if (decoded.startswith("/") or re.search(r"[:\\?#\x00-\x1f]|%[0-9a-f]{2}", decoded, re.I)
                    or any(not p or p == ".." for p in decoded.split("/"))):
                raise ValueError(ref + ": expected a relative resource below the scene directory")
            relative = Path(decoded)
            if relative.suffix.lower() not in formats:
                raise ValueError(ref + ": unsupported resource format")
            key = relative.as_posix()
            if key not in resources:
                if len(resources) >= 128:
                    raise ValueError("too many external glTF resources")
                try:
                    blob = read_asset(path.parent / relative, formats, remaining)
                except (FileNotFoundError, NotADirectoryError):
                    raise Invalid(ref + ": missing external resource") from None
                except OSError:
                    raise ValueError(ref + ": cannot read external resource") from None
                if not blob:
                    raise Invalid(ref + ": empty external resource")
                remaining -= len(blob)
                resources[key] = blob
            if section == "buffers" and entry.get("byteLength") != len(resources[key]):
                raise Invalid(ref + ": external buffer length mismatch")
    manifest = json.dumps([(key, len(blob)) for key, blob in resources.items()]).encode()
    return b"".join((struct.pack("<II", len(manifest), len(data)), manifest, data, *resources.values()))


# Only in-memory bytes reach Khronos. Never grant Node project filesystem access.
GLTF = r"""
const validator = require(VALIDATOR);
const bytes = require('node:fs').readFileSync(0);
const start = 8 + bytes.readUInt32LE(0), end = start + bytes.readUInt32LE(4);
const resources = new Map(), loaded = new Set();
let offset = end;
for (const [key, length] of JSON.parse(bytes.toString("utf8",8,start))) {
    resources.set(key, bytes.subarray(offset,offset+length));
    offset += length;
}
const externalResourceFunction = async uri => {
    const key = decodeURIComponent(uri).split('/').filter(x => x !== '.').join('/');
    if (!resources.has(key)) throw Error("Unknown external resource");
    loaded.add(key);
    return new Uint8Array(resources.get(key));
};
validator.validateBytes(new Uint8Array(bytes.subarray(start,end)), {maxIssues:100,externalResourceFunction}).then(report => {
    const i = report.issues;
    if (loaded.size !== resources.size) throw Error("Unverified external resource");
    // An unreadable image can be only a warning in the standard report.
    // Count it as incomplete even when all referenced bytes were available.
    const incompleteImages = (report.info?.resources ?? []).filter(x =>
        x.storage === 'external' && x.pointer.startsWith('/images/') &&
        !(x.image?.width > 0 && x.image?.height > 0)).length;
    console.log(JSON.stringify({errors:i.numErrors, warnings:i.numWarnings, truncated:i.truncated,
        externalResourcesLoaded:loaded.size > 0, externalResourceCount:loaded.size, incompleteImages,
        issues:i.messages.slice(0,8).map(x => ({code:x.code, pointer:x.pointer, severity:x.severity}))}));
}).catch(() => {console.error("Invalid glTF data"); process.exitCode = 1;});
"""
IMAGE = r"""
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$buffer = New-Object System.IO.MemoryStream
[Console]::OpenStandardInput().CopyTo($buffer)
$buffer.Position = 0
try {
    $image = [System.Drawing.Image]::FromStream($buffer, $false, $true)
    try { [Console]::WriteLine(('{0} {1}' -f $image.Width, $image.Height)) }
    finally { $image.Dispose() }
} catch { [Console]::Error.WriteLine('Invalid image data'); exit 1 }
finally { $buffer.Dispose() }
"""


def external(args, data, chain, work):
    ext = args.file.suffix.lower()

    def need(name):
        if not chain[name]:
            raise ValueError("missing controlled tool: " + name)
        return chain[name]

    def invoke(argv, content=b""):
        env = {"SystemRoot": str(HOST["system_root"]()), "TEMP": str(work), "TMP": str(work), "USERPROFILE": str(work)}
        proc = subprocess.run(argv, input=content, env=env, cwd=work, capture_output=True, timeout=30)
        if proc.returncode:
            diagnostic = (proc.stderr or proc.stdout).decode("utf-8", "replace").replace(str(work), "<scratch>")
            raise Invalid(f"{argv[0].name} ({proc.returncode}): {diagnostic[:1000]}")
        return proc.stdout

    if ext == ".dds":
        texture = work / "texture.dds"
        texture.write_bytes(data)
        report = invoke([need("texdiag"), "info", texture.name]).decode("utf-8", "replace")
        fields = dict(re.findall(r"(?m)^\s*(width|height|depth|mipLevels|arraySize|format|dimension)\s*=\s*(\w+)", report))
        if not {"width", "height", "format", "mipLevels"} <= fields.keys():
            raise ValueError("incomplete DirectXTex diagnostics")
        return {"tool": "texdiag", **{key: int(v) if v.isdigit() else v for key, v in fields.items()}}
    if ext in IMAGES:
        dims = invoke([need("image"), "-NoProfile", "-NonInteractive", "-Command", IMAGE], data)
        width, height = map(int, dims.split())
        return {"tool": "System.Drawing", "width": width, "height": height}
    if ext in {".glb", ".gltf"}:
        payload = gltf_payload(args.file, data)
        lib = need("gltf-validator")
        result = json.loads(invoke([need("node"), "--permission", "--no-addons", "--no-global-search-paths",
                            "--allow-fs-read=" + str(lib.parent), "-e", GLTF.replace("VALIDATOR", json.dumps(str(lib)))], payload))
        if result["errors"] or result["truncated"] or result["incompleteImages"]:
            raise Invalid("gltf-validator: " + json.dumps(result)[:1200])
        return {"tool": "gltf-validator", **result}
    if ext in MEDIA:
        wire = invoke([need("ffprobe"), "-v", "error", "-protocol_whitelist", "pipe",
                       "-format_whitelist", "mov,mp4,m4a,3gp,3g2,mj2,avi,matroska,webm,ogg,flac,aac,mp3",
                       "-show_entries", "stream=codec_type,codec_name,width,height,sample_rate,channels,duration",
                       "-of", "json", "-i", "pipe:0"], data)
        streams = [s for s in json.loads(wire).get("streams", []) if s.get("codec_type") in {"audio", "video"}]
        if not streams:
            raise Invalid("no audio or video stream")
        return {"tool": "ffprobe", "streams": streams[:8], "count": len(streams)}
    copy = work / ("shader" + ext)
    copy.write_bytes(data)
    if ext == ".spv":
        invoke([need("spirv-val"), copy])
        return {"tool": "spirv-val"}
    text = data.decode("utf-8-sig")
    if "\x00" in text or "#" in re.sub(r"(?m)^\s*#\s*version\b", "", text) or "%:" in text or "??=" in text:
        raise ValueError("only standalone shader sources with optional #version are supported")
    if ext == ".hlsl":
        if not args.stage or not re.fullmatch(r"[A-Za-z_]\w{0,127}", args.entry, re.ASCII):
            raise ValueError("supply --stage and a valid HLSL entry point")
        target = work / "shader.dxil"
        invoke([need("dxc"), "-T", args.stage + "_6_0", "-E", args.entry, "-Fo", target, copy])
        return {"tool": "dxc", "bytes": target.stat().st_size}
    target = work / "shader.spv"
    invoke([need("glslc"), copy, "-o", target])
    invoke([need("spirv-val"), target])
    return {"tool": "glslc + spirv-val", "bytes": target.stat().st_size}


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--stage", choices=["vs", "ps", "cs"])
    parser.add_argument("--entry", default="main")
    parser.add_argument("file", type=Path, help="probe or a project-relative asset")
    args = parser.parse_args()
    chain = tools()
    if args.file == Path("probe"):
        print(json.dumps(chain, default=str))
        return 0
    try:
        data = read_asset(args.file)
        metrics = data_check(args.file.suffix.lower(), data)
        if metrics is None:
            if not chain["python"]:
                raise ValueError("Incomplete Windows skill package. Run Setup.ps1")
            if Path(tempfile.gettempdir()).resolve().is_relative_to(Path.cwd()):
                raise ValueError("scratch must be outside the project")
            with tempfile.TemporaryDirectory(prefix="asset-check-") as scratch:
                metrics = external(args, data, chain, Path(scratch))
        result, code = {"ok": True, **metrics}, 0
    except (Invalid, json.JSONDecodeError, expat.ExpatError, csv.Error, wave.Error, EOFError, UnicodeError) as exc:
        result, code = {"ok": False, "diagnostic": str(exc) or "truncated asset"}, 1
    except (ValueError, OSError, RecursionError, subprocess.TimeoutExpired) as exc:
        result = {"ok": False, "diagnostic": "validation timeout" if isinstance(exc, subprocess.TimeoutExpired) else str(exc)}
        code = 2
    print(json.dumps(result))
    return code


if __name__ == "__main__":
    sys.exit(main())
