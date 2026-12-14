"""Test package identities without downloads or filesystem extraction."""
from io import BytesIO
import struct
from zipfile import ZIP_DEFLATED, ZIP_STORED, ZipFile, ZipInfo

from ReaInspection import sample


def package_sample(files, compression=ZIP_DEFLATED):
    stream = BytesIO()
    with ZipFile(stream, "w") as archive:
        for name, data in files.items():
            archive.writestr(ZipInfo(name), data, compress_type=compression)
    return stream.getvalue()


def go_samples():
    # A synthetic inline Go build-info record in each container's data region.
    # None of these fixtures contains code.
    module = (bytes.fromhex("3077af0c9274080241e1c107e6d618e6") + b"path\tOmittedModule\n" +
              bytes.fromhex("f932433186182072008242104116d8f2"))
    record = b"\xff Go buildinf:\x08\x02" + bytes(16) + b"\x08go1.24.2" + bytes([len(module)]) + module
    image = bytearray(sample())
    image[0x108:0x188] = bytes(128)
    image[0x200:] = bytes(1024)
    struct.pack_into("<I", image, 0x1ac, 0xc0000040)
    image[0x200:0x200 + len(record)] = record
    yield "PE", bytes(image)

    image = bytearray(512)
    struct.pack_into("<16sHHIQQQIHHHHHH", image, 0, b"\x7fELF\2\1\1", 2, 62, 1,
                     0, 64, 0, 0, 64, 56, 1, 64, 0, 0)
    struct.pack_into("<II6Q", image, 64, 1, 6, 0, 0x400000, 0x400000, 512, 512, 0x1000)
    image[128:128 + len(record)] = record
    yield "ELF", bytes(image)

    image = bytearray(512)
    struct.pack_into("<8I", image, 0, 0xfeedfacf, 0x01000007, 3, 2, 1, 72, 0, 0)
    struct.pack_into("<II16sQQQQIIII", image, 32, 0x19, 72, b"__DATA", 0x100000000, 512, 0, 512, 3, 3, 0, 0)
    image[128:128 + len(record)] = record
    yield "MACH-O", bytes(image)


def check_rea_packages(inspect):
    def page(data, **options):
        result = inspect(data, "packages", **options)
        assert result["ok"] and 0 < len(result["summary"]) <= 512, result
        assert "Omitted" not in str(result), result
        return result

    spec = b"""<package><metadata><id>Demo.Library</id><version>2.5.0</version>
        <authors>OmittedAuthor</authors><description>OmittedDescription</description>
        <dependencies><group targetFramework="net8.0">
            <dependency id="Demo.Common" version="[1.0, 3.0)" />
            <dependency id="Demo.Text" version="4.0.0" />
        </group></dependencies></metadata></package>"""
    nuget = package_sample({"Library.nuspec": spec, "lib/OmittedFile": b"OmittedPayload"})
    rows = page(nuget)["items"]
    assert rows == ["NuGet Demo.Library · Version 2.5.0", "TargetFramework net8.0",
                    "Dependency Demo.Common [1.0, 3.0) · net8.0", "Dependency Demo.Text 4.0.0 · net8.0"], rows
    first = page(nuget, query="dEpEnDeNcY", limit=1)
    assert first["items"] == rows[2:3] and first["truncated"] and first["next_offset"] == 1, first
    assert page(nuget, query="dependency", limit=1, offset=1)["items"] == rows[3:]
    hidden = package_sample({"Library.nuspec": spec.replace(b"Demo.Text", b"ApiKey.Omitted")})
    assert "ApiKey" not in str(page(hidden))

    manifest = b"""<PackageManifest><Metadata>
        <Identity Id="Demo.Extension" Version="1.5.1" TargetPlatform="win32-x64"/>
        <Description>OmittedDescription</Description>
        </Metadata></PackageManifest>"""
    vsix = package_sample({
        "extension.vsixmanifest": manifest,
        "extension/package.json": b'{"name":"Extension","version":"1.5.1","publisher":"Demo","main":"Omitted.js"}',
        "extension/Omitted.js": b"OmittedScript", "extension/Omitted.node": b"OmittedPayload",
    }, ZIP_STORED)
    # The optional member's body has an invalid checksum. No hash or payload
    # read should be requested when inspecting the manifest.
    rows = page(vsix.replace(b"OmittedPayload", b"OmittedChanged"))["items"]
    assert rows == ["VSIX Demo.Extension · Version 1.5.1", "TargetPlatform win32-x64",
                    "package.json Extension · Version 1.5.1"], rows
    for kind, image in go_samples():
        assert page(image)["items"] == ["Go compiler · go1.24.2", kind + " · amd64 · 64-bit"]
    for data, code in (
            (sample(), "UNSUPPORTED_FORMAT"),
            (package_sample({"file.txt": b"Omitted"}), "UNSUPPORTED_FORMAT"),
            (package_sample({"Library.nuspec": b"broken"}), "PARSE_FAILED"),
            (package_sample({"extension.vsixmanifest": manifest, "Library.nuspec": spec}), "PARSE_FAILED"),
            (package_sample({"Library.nuspec": b"x" * 262145}), "PARSE_LIMIT")):
        result = inspect(data, "packages")
        assert result.get("ok") is False and result["code"] == code, result
    print("Verified NuGet and VSIX declarations, Go build version, omitted payloads and manifest budget")
