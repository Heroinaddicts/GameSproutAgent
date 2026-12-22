"""Install or verify the pinned Windows engineering tools. Only --fetch uses the network."""

import argparse
from contextlib import ExitStack, contextmanager
import hashlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import stat
import struct
import tarfile
import tempfile
import xml.etree.ElementTree as ET
import zipfile


FFMPEG = {
    "arm64": ("winarm64", "0d91981355769963cc162f9d7c8c9ac549afd3052e100f18ff50a55cf35a9bf6"),
    "x64": ("win64", "b98f12e741dfbf29efaa58d9501a1be39bb695d64000d52c7831ed79de238005"),
}
DIRECTXTEX = {
    "arm64": ("_arm64", "e5851e419edf2bd3b86fd314eaf21e27637863bad7b1970f81c3fb8fc7f50696",
              "9fb570babffa8e8e38276d6b110c24cfa6432fad325a014bf203ada03d1d8ef9"),
    "x64": ("", "0148eb9e284d3f9e21e792f289c544d83588710594c78f362a69533e1359cd8b",
            "0b45ededa2cd2ef99e90bdbbc4c201ed96e1cf6497ce188c8a6aedca91f7fa3c"),
}
DXC_VERSION = "1.10.2611.19"
DXC_ARCHIVE = f"microsoft.direct3d.dxc.{DXC_VERSION}.nupkg"
DXC_TREE = {
    "arm64": (0xaa64, "af4325dc4c4db8f15f58dcb0bbb028f1fbedc1dbfb4e6155ba3c6a27f6aa9176"),
    "x64": (0x8664, "cd09d053ef80b2c0165b1a863bdb621eba6aed568da2e4b31bd6f27cf84d236c"),
}
APICOMPAT_VERSION = "11.0.101"
APICOMPAT_ARCHIVE = f"microsoft.dotnet.apicompat.tool.{APICOMPAT_VERSION}.nupkg"
APICOMPAT_TREE = "8236a60020b34bc9e1e14a6f5b5fac747262c395b66d1c93c0261e234480fe6b"
TS_ARCHIVE = "typescript-5.9.3.tgz"
TS_TREE = "7f79e9ea4ae7b0634bd50da57892661946f02cabd2886a120ef23843d630d542"
# REA's playwright-core/browsers.json, chromium-headless-shell revision 1255.
# Chrome for Testing ships the same win64 payload for both Windows hosts.
CHROMIUM_VERSION = "159.0.8154.6"
CHROMIUM_ROOT = "chrome-headless-shell-win64"
CHROMIUM_ARCHIVE = f"{CHROMIUM_ROOT}-{CHROMIUM_VERSION}.zip"
CHROMIUM_URL = (f"https://storage.googleapis.com/chrome-for-testing-public/{CHROMIUM_VERSION}/"
                f"win64/{CHROMIUM_ROOT}.zip")
CHROMIUM_SHA256 = "5db6a6948e6d1299ea3bc87c420d467bf343feae186a316921c930ce02056af5"
# Typed records include empty directories, exactly as in the deployed Web skill.
CHROMIUM_TREE = "69697437f651edaa18b6ca9df6146c6dd759a7e1e852e6fd44963bcff59a23f1"
# The ilspycmd metapackage only selects a runtime. The official portable
# payload includes the CLI, its .NET 10 dependencies and Windows runtime assets.
ILSPY_VERSION = "11.3.0.10298"
ILSPY_ARCHIVE = f"ilspycmd.any.{ILSPY_VERSION}.nupkg"
ILSPY_SHA256 = "5c4ca58e1ce27bcf7fc1b3b73afdf97e40a7132647e59f5d8577c4d0605663c4"
ILSPY_ROOT = "tools/net10.0/any/"
ILSPY_TREE_SHA256 = "cea77715be53cf2c835ab7e8c625be1d91d6803627aa2230b25c7be9b97baf65"
# The NuGet package declares MIT but omits the text. Include the exact LICENSE
# from https://github.com/icsharpcode/ILSpy/blob/fd0a28d0fd441f7b0cf4e586c81ec9579238ca4f/LICENSE
ILSPY_LICENSE = b"""MIT license

Copyright (c) 2011-2025 AlphaSierraPapa for the ILSpy team

Permission is hereby granted, free of charge, to any person obtaining a copy of this
software and associated documentation files (the "Software"), to deal in the Software
without restriction, including without limitation the rights to use, copy, modify, merge,
publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or
substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE."""

# The optional upstream LLVM archive uses a shorter name in the offline cache.
LLVM_ARCHIVE = "llvm-arm64.tar.zst"
LLVM_ROOT = "clang+llvm-23.1.7-aarch64-pc-windows-msvc/"
LLVM_SHA256 = "2e4f02678e1c895e9fcc86b2da544fb35b3622d8b2dc46a591b54980ed462d7b"
LLVM_URL = ("https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/"
            "clang%2Bllvm-23.1.7-aarch64-pc-windows-msvc.tar.zst")
LICENSES = (
    ("wabt", "LICENSE", "WebAssembly/wabt/1.0.42/LICENSE",
     "cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30"),
    ("directxtex", "LICENSE", "microsoft/DirectXTex/dec2026/LICENSE",
     "c2cfccb812fe482101a8f04597dfc5a9991a6b2748266c47ac91b6a5aae15383"),
    ("llvm", "LICENSE.txt", "llvm/llvm-project/llvmorg-23.1.7/llvm/LICENSE.TXT",
     "8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee"),
)


def packages(arch):
    platform, digest = FFMPEG[arch]
    name = f"ffmpeg-n8.1.4-43-gfc652537fd-{platform}-lgpl-8.1"
    yield ("https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/"
           f"autobuild-2026-12-21-12-44/{name}.zip", digest, name, "ffmpeg",
           ("bin/ffmpeg.exe", "bin/ffprobe.exe", "LICENSE.txt"))
    # WABT publishes one Windows x64 package, also used under Windows on ARM.
    yield ("https://github.com/WebAssembly/wabt/releases/download/1.0.42/wabt-1.0.42-windows-x64.tar.gz",
           "62f1eb2b51aa57cf0f0b8ba333bf2c72a049930aa9c5de01dcad271c4fe48c88",
           "wabt-1.0.42", "wabt", ("bin/wasm-validate.exe", "bin/wat2wasm.exe", "bin/wasm2wat.exe",
                                    "bin/wasm-objdump.exe"))
    yield (f"https://registry.npmjs.org/typescript/-/{TS_ARCHIVE}",
           "10e108c9cf7d5f2879053dff18515fb405abf2ccef63eaaf017d9c571687a1d3", "package/", "typescript", ())
    yield (f"https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.dxc/{DXC_VERSION}/{DXC_ARCHIVE}",
           "df55c8830e00dbda9b43331bc9fded0c48f9429f5ca1a5349d8b5aac4bb22a9d",
           f"build/native/bin/{arch}/", "dxc", ())
    yield (f"https://api.nuget.org/v3-flatcontainer/microsoft.dotnet.apicompat.tool/{APICOMPAT_VERSION}/{APICOMPAT_ARCHIVE}",
           "5b2684fd9984e706d33b5731484db04b87b6848c0bf2fd506c2920f9c714fe64",
           "tools/net10.0/any/", "apicompat", ())
    yield ("https://bitbucket.org/iBotPeaches/apktool/downloads/apktool_3.0.3.jar",
           "dbf930b076c6b9be08d57c449cacefc3bdd6b71ebd59b3066fc0e1f5b14f9423", None, "apktool", ("apktool.jar",))
    yield ("https://github.com/1013503897/jadx-headless-mcp/releases/download/v0.8.0/jadx-headless-mcp-0.8.0-all.jar",
           "4b9a01c23845c123c217840182d2b5f2c26a7ca20dec3d08810b310fc80a2372", None, "jadx", ("jadx.jar",))
    yield ("https://registry.npmjs.org/gltf-validator/-/gltf-validator-2.0.0-dev.3.10.tgz",
           "4e03dbdc3bc0d1342afd5d2d7ae341a7e3474502ccb872b02dbbaddaee0fdec6",
           "package", "gltf-validator", ("index.js", "module.mjs", "gltf_validator.dart.js",
           "package.json", "validation.schema.json", "NOTICES", "LICENSE", "ISSUES.md", "README.md"))
    suffix, diag, conv = DIRECTXTEX[arch]
    for name, fingerprint in (("texdiag", diag), ("texconv", conv)):
        yield (f"https://github.com/microsoft/DirectXTex/releases/download/dec2026/{name}{suffix}.exe",
               fingerprint, None, "directxtex", (name + ".exe",))
    yield (f"https://api.nuget.org/v3-flatcontainer/ilspycmd.any/{ILSPY_VERSION}/{ILSPY_ARCHIVE}",
           ILSPY_SHA256, ILSPY_ROOT, "ilspycmd", ())
    for name, version, fingerprint in (
        ("netstandard.library", "2.0.3", "3eb87644f79bcffb3c0331dbdac3c7837265f2cdf58a7bfd93e431776f77c9ba"),
        ("microsoft.netcore.platforms", "1.1.0", "15e338d24b5c39b4099389cc612841eb51ff13c07bb4829f97d39b27420e7023"),
    ):
        filename = f"{name}.{version}.nupkg"
        yield (f"https://api.nuget.org/v3-flatcontainer/{name}/{version}/{filename}",
               fingerprint, None, "nuget", (filename,))


def inputs(args):
    for package in packages(args.arch):
        yield (package[0].rsplit("/", 1)[-1], *package)
    yield CHROMIUM_ARCHIVE, CHROMIUM_URL, CHROMIUM_SHA256, CHROMIUM_ROOT, "chromium", ()
    llvm = args.with_llvm or (args.arch == "arm64" and os.path.lexists(args.packages / LLVM_ARCHIVE))
    if llvm:
        yield LLVM_ARCHIVE, LLVM_URL, LLVM_SHA256, LLVM_ROOT, "llvm", ()
    for folder, name, remote, sha in LICENSES:
        if folder == "llvm" and not llvm:
            continue
        local = f"{folder}-{name}"
        yield local, "https://raw.githubusercontent.com/" + remote, sha, None, folder, (name,)


def direct(path, *, directory=False):
    info = path.lstat()
    kind = stat.S_ISDIR(info.st_mode) if directory else stat.S_ISREG(info.st_mode) and info.st_nlink == 1
    if (not kind or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            or path.resolve(strict=True) != path):
        raise ValueError(f"Expected a direct, unlinked path: {path}")
    return info


def prepare_directory(path):
    # Check ancestors before creating anything inside a redirected tree.
    for folder in (*reversed(path.parents), path):
        if not os.path.lexists(folder):
            folder.mkdir(exist_ok=True)
        direct(folder, directory=True)


def digest(stream, output=None):
    sha = hashlib.sha256()
    for block in iter(lambda: stream.read(1024 * 1024), b""):
        sha.update(block)
        if output is not None:
            output.write(block)
    return sha.hexdigest()


def fetch(path, url, expected):
    import urllib.request

    client = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with tempfile.TemporaryDirectory(dir=path.parent) as scratch:
        download = Path(scratch) / path.name
        with client.open(url, timeout=60) as response, download.open("xb") as out:
            if digest(response, out) != expected:
                raise ValueError(f"Unexpected SHA-256 for {path.name}")
        # Publish only a complete download, without replacing any cache entry.
        os.link(download, path)


def unpack(stream, zipped, root, folder, names, accept):
    # Open only the explicitly declared members. Never extract an archive path.
    if root is None:
        return accept(f"{folder}/{names[0]}", stream)
    with (zipfile.ZipFile(stream) if zipped else tarfile.open(fileobj=stream, mode="r:gz")) as archive:
        for name in names:
            member = f"{root}/{name}"
            if zipped:
                info = archive.getinfo(member)
                if info.is_dir() or stat.S_ISLNK(info.external_attr >> 16):
                    raise ValueError(f"Invalid ZIP member: {member}")
                source = archive.open(info)
            else:
                info = archive.getmember(member)
                if not info.isfile():
                    raise ValueError(f"Invalid tar member: {member}")
                source = archive.extractfile(info)
            with source:
                accept(f"{folder}/{name}", source)


def install_tree(folder, files, expected, accept):
    # Check the full selection before any archive-derived name reaches disk.
    tree = hashlib.sha256()
    for name in sorted(files):
        tree.update(name.encode() + b"\0" + hashlib.sha256(files[name]).digest())
    if tree.hexdigest() != expected:
        raise ValueError(f"Unexpected {folder} installation content")
    for name, data in files.items():
        accept(f"{folder}/{name}", io.BytesIO(data))


def unpack_chromium(stream, accept):
    # The whole ZIP is pinned. Validate every name before streaming the large
    # executable and resources through the ordinary component installer.
    prefix = CHROMIUM_ROOT + "/"
    with zipfile.ZipFile(stream) as archive:
        members = {}
        for entry in archive.infolist():
            name = entry.filename.removeprefix(prefix)
            if (entry.filename != prefix + name or entry.is_dir() or stat.S_ISLNK(entry.external_attr >> 16)
                    or entry.external_attr & stat.FILE_ATTRIBUTE_REPARSE_POINT or name.casefold() in members
                    or any(not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.+-]*", part) or part.endswith(".")
                           for part in name.split("/"))):
                raise ValueError("Unexpected Chrome Headless Shell ZIP entry")
            members[name.casefold()] = entry
        if (len(members) != 288 or sum(entry.file_size for entry in members.values()) != 300652590
                or not {"about", "license.headless_shell", "chrome-headless-shell.exe"} <= members.keys()):
            raise ValueError("Incomplete Chrome Headless Shell package")
        for entry in members.values():
            with archive.open(entry) as data:
                accept("chromium/" + entry.filename[len(prefix):], data)


def verify_chromium(root):
    # Share the Windows path, file identity and tree checks with the runtime.
    script = Path(__file__).resolve().parents[1] / "Skills/dotnet-engineering/scripts/backend.py"
    direct(script)
    backend = runpy.run_path(str(script))
    backend["check_directory"](root)
    for path in root.iterdir():
        if path.suffix.lower() in (".exe", ".dll"):
            with backend["checked_file"](path) as stream:
                header = stream.read(64)
                if len(header) != 64 or header[:2] != b"MZ":
                    raise ValueError("Invalid Chrome Headless Shell executable")
                stream.seek(struct.unpack_from("<I", header, 60)[0])
                if stream.read(6) != struct.pack("<4sH", b"PE\0\0", 0x8664):
                    raise ValueError("Expected the win64 Chrome Headless Shell package")
    if backend["_fingerprint"](root) != CHROMIUM_TREE:
        raise ValueError("Unexpected Chrome Headless Shell installation content")


def unpack_typescript(stream, root, accept):
    files = {}
    with tarfile.open(fileobj=stream, mode="r:gz") as archive:
        for member in archive:
            if not member.name.startswith(root):
                continue
            name = member.name[len(root):]
            if (name not in {"lib/typescript.js", "package.json", "LICENSE.txt", "ThirdPartyNoticeText.txt"}
                    and not re.fullmatch(r"lib/lib[.a-z0-9]*\.d\.ts", name)):
                continue
            if not member.isfile() or member.linkname or name in files:
                raise ValueError(f"Invalid TypeScript member: {member.name}")
            with archive.extractfile(member) as source:
                files[name] = source.read()
    install_tree("typescript", files, TS_TREE, accept)


def unpack_microsoft(stream, root, folder, arch, accept):
    dxc = folder == "dxc"
    package, version = (("Microsoft.Direct3D.DXC", DXC_VERSION) if dxc else
                        ("Microsoft.DotNet.ApiCompat.Tool", APICOMPAT_VERSION))
    machine, expected = DXC_TREE[arch]
    files = {}
    with zipfile.ZipFile(stream) as archive:
        metadata = ET.fromstring(archive.read(package + ".nuspec")).find("{*}metadata")
        if (metadata is None or metadata.findtext("{*}id") != package
                or metadata.findtext("{*}version") != version):
            raise ValueError(f"Unexpected package identity for {package}")
        for member in archive.infolist():
            path = member.filename
            if dxc:
                if path in ("LICENCE-MIT.txt", "LICENSE-LLVM.txt", "LICENSE-MS.txt"):
                    name = path
                elif path.startswith(root) and path[len(root):] in ("dxc.exe", "dxcompiler.dll", "dxil.dll"):
                    name = "bin/" + path[len(root):]
                else:
                    continue
            elif path.startswith(root) or path == "LICENSE.txt":
                name = path.removeprefix(root)
            else:
                continue
            if (member.is_dir() or stat.S_ISLNK(member.external_attr >> 16) or name in files
                    or not all(re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*", s) for s in name.split("/"))):
                raise ValueError(f"Invalid {package} member: {path}")
            data = archive.read(member)
            if dxc and name.startswith("bin/"):
                pe = int.from_bytes(data[60:64], "little")
                if data[:2] != b"MZ" or data[pe:pe+6] != b"PE\0\0" + struct.pack("<H", machine):
                    raise ValueError(f"Unexpected architecture for {path}")
            files[name] = data
    install_tree(folder, files, expected if dxc else APICOMPAT_TREE, accept)


def unpack_ilspy(stream, accept):
    # Use the declared runtime layout, including the Windows-specific DLLs.
    # Match the whole set before creating any destinations from those names.
    with zipfile.ZipFile(stream) as archive:
        metadata = ET.fromstring(archive.read("ilspycmd.any.nuspec")).find("{*}metadata")
        if (metadata is None or metadata.findtext("{*}id") != "ilspycmd.any"
                or metadata.findtext("{*}version") != ILSPY_VERSION or metadata.findtext("{*}license") != "MIT"):
            raise ValueError("Unexpected ILSpyCmd package identity or license")
        deps = json.loads(archive.read(ILSPY_ROOT + "ilspycmd.deps.json"))
        targets = deps["targets"][".NETCoreApp,Version=v10.0"]
        expected = {asset.get("localPath", path) for target in targets.values()
                    for kind in ("runtime", "runtimeTargets") for path, asset in target.get(kind, {}).items()}
        expected.update({"DotnetToolSettings.xml", "ilspycmd.deps.json", "ilspycmd.runtimeconfig.json",
                         "ICSharpCode.Decompiler.xml", "ilspycmd.pdb"})
        entries = [item for item in archive.infolist() if item.filename.startswith(ILSPY_ROOT)]
        if (len(entries) != len(expected) or "ilspycmd.dll" not in expected or
                {item.filename for item in entries} != {ILSPY_ROOT + name for name in expected}):
            raise ValueError("Unexpected or missing ILSpyCmd runtime dependencies")
        files = {"LICENSE": ILSPY_LICENSE}
        for item in entries:
            name = item.filename[len(ILSPY_ROOT):]
            if (item.is_dir() or stat.S_ISLNK(item.external_attr >> 16) or not re.fullmatch(
                    r"(?:runtimes/win/lib/net10\.0/)?[A-Za-z0-9_][A-Za-z0-9_.-]*\.(?:dll|json|xml|pdb)", name)):
                raise ValueError(f"Invalid ILSpyCmd member: {name}")
            files[name] = archive.read(item)
    install_tree("ilspycmd", files, ILSPY_TREE_SHA256, accept)


def unpack_llvm(stream, accept):
    try:
        from compression import zstd
    except ImportError as exc:
        raise ValueError("LLVM deployment requires Python 3.14+ with compression.zstd") from exc
    options = {zstd.DecompressionParameter.window_log_max: 30}
    drivers = {"bin/clang.exe", "bin/clang-cl.exe", "bin/clang-format.exe", "bin/clang-tidy.exe"}
    selected = set()
    with zstd.ZstdFile(stream, options=options) as source, \
            tarfile.open(fileobj=source, mode="r|", stream=True, bufsize=1024 * 1024) as archive:
        for member in archive:
            if member.isdir() or not member.name.startswith(LLVM_ROOT):
                continue
            name = member.name[len(LLVM_ROOT):]
            if name not in drivers and not name.startswith("lib/clang/23/include/"):
                continue
            if (not member.isfile() or member.linkname or name.casefold() in selected or
                    any(not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_+.-]*", part) or part.endswith(".")
                        for part in name.split("/"))):
                raise ValueError(f"Invalid LLVM member: {member.name}")
            selected.add(name.casefold())
            with archive.extractfile(member) as data:
                accept("llvm/" + name, data)
    if not drivers <= selected or len(selected) != 310:
        raise ValueError("Expected Clang drivers, format, tidy and the complete LLVM 23 resource headers")


@contextmanager
def checked_archive(path, expected):
    info = direct(path)
    with path.open("rb") as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())) or digest(stream) != expected:
            raise ValueError(f"Unexpected package or SHA-256: {path}")
        stream.seek(0)
        yield stream
        after = direct(path)
        if not os.path.samestat(info, after) or after.st_mtime_ns != info.st_mtime_ns:
            raise ValueError(f"Package changed during verification: {path}")


def collect(args, accept=None):
    errors = []
    for local, url, expected, root, folder, names in inputs(args):
        path = args.packages / local
        try:
            if args.fetch and not os.path.lexists(path):
                fetch(path, url, expected)
            with checked_archive(path, expected) as stream:
                if accept is None:
                    continue
                if path.name == LLVM_ARCHIVE:
                    unpack_llvm(stream, accept)
                elif path.name == CHROMIUM_ARCHIVE:
                    unpack_chromium(stream, accept)
                elif path.name == TS_ARCHIVE:
                    unpack_typescript(stream, root, accept)
                elif path.name in (DXC_ARCHIVE, APICOMPAT_ARCHIVE):
                    unpack_microsoft(stream, root, folder, args.arch, accept)
                elif path.name == ILSPY_ARCHIVE:
                    unpack_ilspy(stream, accept)
                else:
                    unpack(stream, path.suffix == ".zip", root, folder, names, accept)
        except (OSError, ValueError) as error:
            if accept is not None:
                raise
            errors.append(f"{local}: {error}")
    if errors:
        raise ValueError("Missing or invalid offline inputs:\n  " + "\n  ".join(errors))


def inventory(root):
    """Visit disk names only. No file path is ever taken from a saved record."""
    files = {}

    def visit(directory):
        direct(directory, directory=True)
        names = list(directory.iterdir())
        if not names:
            raise ValueError(f"Empty deployed directory: {directory}")
        for path in names:
            if stat.S_ISDIR(path.lstat().st_mode):
                visit(path)
            else:
                info = direct(path)
                with path.open("rb") as source:
                    if not os.path.samestat(info, os.fstat(source.fileno())):
                        raise ValueError(f"Replaced engineering tool: {path}")
                    files[path.relative_to(root).as_posix()] = digest(source)
                after = direct(path)
                if not os.path.samestat(info, after) or after.st_mtime_ns != info.st_mtime_ns:
                    raise ValueError(f"Modified engineering tool: {path}")
    visit(root)
    return files


def record(root, arch, files):
    return json.dumps(dict(version=1, arch=arch, root=str(root), files=files),
                      sort_keys=True, separators=(",", ":")).encode("ascii")


def read_record(path):
    if path and os.path.lexists(path):
        direct(path)
        return path.read_bytes()


def publish_record(path, data, prior):
    if not path or prior == data:
        return
    prepare_directory(path.parent)
    out = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
    pending = Path(out.name)
    try:
        with out:
            out.write(data)
            out.flush()
            os.fsync(out.fileno())
        if read_record(path) != prior:
            raise ValueError("Engineering build record changed during installation")
        os.replace(pending, path)
    finally:
        pending.unlink(missing_ok=True)


@contextmanager
def exclusive(path):
    # Do not enumerate, interrupt or signal processes. Win32 denies this open
    # for a loaded executable image or a file in active use. Never write it.
    if os.name != "nt":
        yield
        return
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    create = kernel.CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    handle = create(str(path), 0xC0000000, 0, None, 3, 0x00200000, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ValueError(f"Cannot replace an active or protected installation: {path} "
                         f"(Windows {ctypes.get_last_error()})")
    try:
        yield
    finally:
        kernel.CloseHandle(wintypes.HANDLE(handle))


def materialize(args, stage=None):
    files = {}

    def accept(key, source):
        if key in files:
            raise ValueError(f"Duplicate engineering tool: {key}")
        if stage is None:
            files[key] = digest(source)
            return
        path = stage / key
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("xb") as out:
            files[key] = digest(source, out)

    collect(args, accept)
    return files


def replace_tree(args, root, stage, old, files, stamp, prior):
    with ExitStack() as guard:
        for app in (args.app, root.parent / "AgentAppTestHost.exe"):
            if os.path.lexists(app):
                direct(app)
                guard.enter_context(exclusive(app))
        backup = None
        if old is not None:
            if inventory(root) != old:
                raise ValueError("Engineering tools changed during staging")
            for key in old:
                with exclusive(root / key):
                    pass
            # The backup is never owned by a TemporaryDirectory cleanup.
            parent = stamp.parent if stamp else root.parent
            prepare_directory(parent)
            backup = Path(tempfile.mkdtemp(prefix="previous-engineering-", dir=parent))
            try:
                (backup / "installed.json").write_bytes(record(root, args.arch, old))
                root.rename(backup / root.name)
            except BaseException:
                (backup / "installed.json").unlink(missing_ok=True)
                backup.rmdir()
                raise
        try:
            stage.rename(root)
            try:
                publish_record(stamp, record(root, args.arch, files), prior)
            except BaseException:
                root.rename(stage)
                raise
        except BaseException:
            if backup:
                (backup / root.name).rename(root)
                (backup / "installed.json").unlink()
                backup.rmdir()
            raise
        if backup:
            print("Preserved previous engineering installation:", backup)


def deploy(args, root):
    stamp = args.stamp
    prior = read_record(stamp)
    old = inventory(root) if os.path.lexists(root) else None
    if prior is not None and (old is None or prior != record(root, args.arch, old)):
        raise ValueError("Installed engineering tree differs from its build record; left untouched")
    if args.verify and (old is None or (stamp and prior is None)):
        raise ValueError("Missing engineering tools or build record")
    expected = None
    if old is not None:
        expected = materialize(args)
        if expected == old:
            verify_chromium(root / "chromium")
            publish_record(stamp, record(root, args.arch, expected), prior)
            return
        if args.verify:
            raise ValueError("Installed engineering tools do not match the pinned packages")
        components = {key.split("/", 1)[0] for key in old}
        if not components.issubset({key.split("/", 1)[0] for key in expected}):
            raise ValueError("Refusing to drop an installed component; check the selected packages")
        # Without an independent previous build record only complete components
        # provable against this very set of pins can be retained.
        if prior is None and old != {k: v for k, v in expected.items() if k.split("/", 1)[0] in components}:
            raise ValueError("Cannot authenticate the previous tool installation; use a fresh build directory")
    with tempfile.TemporaryDirectory(prefix=".engineering-", dir=root.parent) as scratch:
        stage = Path(scratch) / root.name
        files = materialize(args, stage)
        if (expected is not None and expected != files) or inventory(stage) != files:
            raise ValueError("Engineering package contents changed during staging")
        verify_chromium(stage / "chromium")
        replace_tree(args, root, stage, old, files, stamp, prior)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--packages", required=True, type=Path)
    parser.add_argument("--arch", required=True, type=str.lower, choices=FFMPEG)
    parser.add_argument("--app", type=Path, help="Absolute launcher path (may be pre-link)")
    parser.add_argument("--stamp", type=Path, help="Build-owned absolute record path outside EngineeringTools")
    parser.add_argument("--with-llvm", action="store_true", help="Fetch or require ARM64 LLVM and its license")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--verify", action="store_true", help="Read-only comparison against the pinned packages")
    mode.add_argument("--check-packages", action="store_true", help="Verify all pinned offline archives without installation")
    mode.add_argument("--fetch", action="store_true", help="Only fill missing cache files, without deploying")
    args = parser.parse_args()
    if args.with_llvm and args.arch != "arm64":
        parser.error("--with-llvm is only available for arm64")
    if (args.fetch or args.check_packages) and (args.app or args.stamp):
        parser.error("cache preparation and checking do not take --app or --stamp")
    if not (args.fetch or args.check_packages or args.app):
        parser.error("--app is required for deployment and verification")
    for path in (args.packages, args.app, args.stamp):
        if path and (not path.is_absolute() or ".." in path.parts):
            parser.error("Only absolute paths without traversal are accepted")
    if args.fetch:
        prepare_directory(args.packages)
    if os.path.lexists(args.packages) or not args.check_packages:
        direct(args.packages, directory=True)
    if args.fetch or args.check_packages:
        collect(args)
        print("Verified engineering packages:", args.packages)
        return
    root = args.app.parent / "EngineeringTools"
    if (args.packages.is_relative_to(root) or root.is_relative_to(args.packages)
            or (args.stamp and (args.stamp.is_relative_to(root) or args.stamp == args.app
                                or args.stamp.is_relative_to(args.packages)))):
        parser.error("keep the cache, installation and build record separate")
    if not args.verify:
        prepare_directory(root.parent)
    direct(root.parent, directory=True)
    deploy(args, root)
    print("Verified engineering tools:", root)


if __name__ == "__main__":
    try:
        main()
    except (KeyError, OSError, ValueError, ET.ParseError, tarfile.TarError, zipfile.BadZipFile) as error:
        raise SystemExit(f"Toolchain deployment failed: {error}")
