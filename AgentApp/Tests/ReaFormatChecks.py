"""Offline directory checks for the embedded REA runner, with inert in-memory files."""
from io import BytesIO
import struct
from zipfile import ZipFile, ZipInfo


def resource_sample():
    """PE32+ with one read-only section containing a type/name/language tree."""
    data = bytearray(1024)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3c, 0x80)
    struct.pack_into("<4sHHIIIHH", data, 0x80, b"PE\0\0", 0x8664, 1, 0, 0, 0, 240, 0x2022)
    struct.pack_into("<H", data, 0x98, 0x20b)
    struct.pack_into("<QII", data, 0xb0, 0x180000000, 4096, 512)
    struct.pack_into("<II", data, 0xd0, 8192, 512)
    struct.pack_into("<I", data, 0x104, 16)
    struct.pack_into("<II", data, 0x118, 0x1000, 128)
    struct.pack_into("<8sIIII12xI", data, 0x188, b".rsrc", 128, 0x1000, 512, 512, 0x40000040)
    for offset, key, target in ((0, 10, 0x80000018), (24, 42, 0x80000030), (48, 1033, 72)):
        struct.pack_into("<14xHII", data, 512 + offset, 1, key, target)
    struct.pack_into("<IIII", data, 512 + 72, 0x1060, 8, 0, 0)
    data[608:616] = b"DATAONLY"
    return bytes(data)


def elf_sample():
    """ELF64 with two declarations of the same GNU build ID and one BSS section."""
    names = b"\0.shstrtab\0.note.gnu.build-id\0.bss\0"
    notes = struct.pack("<III4s4s", 4, 4, 3, b"GNU", b"\x12\x34\x56\x78") * 2
    data = bytearray(360 + len(notes))
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\2\1\1", 1, 62, 1,
                     0, 0, 64, 0, 64, 0, 0, 64, 4, 1)
    for index, (section, kind, offset, size) in enumerate((
        (b".shstrtab", 3, 320, len(names)), (b".note.gnu.build-id", 7, 360, len(notes)),
        (b".bss", 8, 400, 4096)
    ), 1):
        struct.pack_into("<IIQQQQIIQQ", data, 64 + 64 * index, names.index(section),
                         kind, 0, 0, offset, size, 0, 0, 1 if kind == 3 else 4, 0)
    data[320:320+len(names)] = names
    data[360:] = notes
    return bytes(data)


def macho_sample(universal=False):
    """An x86_64 Mach-O object with a single eight-byte data section."""
    cpu = 0x01000007
    thin = struct.pack("<8I", 0xfeedfacf, cpu, 3, 1, 1, 152, 0, 0)
    thin += struct.pack("<II16sQQQQIIII", 0x19, 152, b"__DATA", 0, 8, 184, 8, 1, 1, 1, 0)
    thin += struct.pack("<16s16sQQ8I", b"__const", b"__DATA", 0, 8, 184, 0, 0, 0, 0, 0, 0, 0)
    thin += b"DATAONLY"
    if not universal:
        return thin
    header = struct.pack(">7I", 0xcafebabe, 1, cpu, 3, 4096, len(thin), 12)
    return header.ljust(4096, b"\0") + thin


def archive_sample():
    stream = BytesIO()
    with ZipFile(stream, "w") as archive:
        archive.writestr(ZipInfo("notes/"), b"")
        for path in ("notes/Alpha.txt", "notes/乙.txt", ".env.local"):
            archive.writestr(ZipInfo(path), b"DATAONLY")
        archive.comment = b"COMMENTONLY"
    # The central directory remains readable even with a wrong payload CRC.
    return stream.getvalue().replace(b"DATAONLY", b"BODYONLY")


def check_rea_formats(inspect):
    def rows(data, view, **options):
        result = inspect(data, view, **options)
        assert result["ok"] and 0 < len(result["summary"]) <= 512, result
        assert all(marker not in str(result) for marker in ("DATAONLY", "BODYONLY", "COMMENTONLY")), result
        return result["items"]

    pe = resource_sample()
    section, = rows(pe, "sections")
    assert ".rsrc" in section and "offset=0x200" in section and "512 bytes" in section, section
    resource, = rows(pe, "pe_resources")
    assert all(token in resource for token in ("type=#10", "name=#42", "lang=#1033", "8 bytes")), resource
    elf = elf_sample()
    assert rows(elf, "elf_notes") == ["GNU Build ID 12345678"]
    names, note, bss = rows(elf, "sections")
    assert ".shstrtab" in names and ".note.gnu.build-id" in note and ".bss" in bss and "offset=-" in bss
    for universal, offset in ((False, "0xb8"), (True, "0x10b8")):
        section, = rows(macho_sample(universal), "sections")
        assert "__DATA,__const" in section and "offset=" + offset in section, section

    wasm_header = b"\0asm\1\0\0\0"
    wasm = wasm_header + b"\x01\x04\x01\x60\0\0\x07\x01\0\0\x0d\x04demoDATAONLY"
    types, exports, custom = rows(wasm, "wasm")
    assert "Type" in types and "count=1" in types and "Export" in exports and "demo" in custom
    assert not rows(wasm_header, "wasm")
    archive = archive_sample()
    files = rows(archive, "archive")
    assert len(files) == 3 and "notes/Alpha.txt" in files[0] and "notes/乙.txt" in files[1], files
    assert "8 bytes" in files[0] and ".env" not in str(files), files
    page = inspect(archive, "archive", query="NoTeS/", limit=1)
    assert page["items"] == files[:1] and page["next_offset"] == 1 and page["truncated"], page
    assert rows(archive, "archive", query="NoTeS/", limit=1, offset=1) == files[1:2]

    for view in ("sections", "pe_resources", "elf_notes", "archive", "wasm"):
        result = inspect(b"plain text", view)
        assert result.get("ok") is False and result.get("code") == "UNSUPPORTED_FORMAT", result
    for view, malformed in (("pe_resources", pe[:-1]), ("elf_notes", elf[:-1]),
                            ("wasm", wasm[:-1]), ("wasm", wasm_header + b"\x01\x80"),
                            ("archive", archive[:-1])):
        result = inspect(malformed, view)
        assert result.get("ok") is False and result.get("code") == "PARSE_FAILED", (view, result)
    result = inspect(wasm_header + b"\0\1\0" * 4097, "wasm")
    assert result.get("ok") is False and result.get("code") == "PARSE_LIMIT", result
    print("Verified PE, ELF and Mach-O sections, PE resources, GNU build IDs, Wasm and ZIP directories")
