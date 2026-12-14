"""Synthetic static metadata fixtures for the restricted local REA process."""

from io import BytesIO
import json
import struct
import tarfile


def _model():
    header = json.dumps({
        "__metadata__": {"note": "HIDDEN"},
        "HIDDEN": {"dtype": "F32", "shape": [2, 3], "data_offsets": [0, 24]},
    }).encode()
    return struct.pack("<Q", len(header)) + header + bytes(24)


def _deb():
    def member(name, data):
        header = b"%-16s%-12d%-6d%-6d%-8s%-10d\x60\n" % (name, 0, 0, 0, b"100644", len(data))
        return header + data + (b"\n" if len(data) & 1 else b"")

    control = b"Package: demo\nVersion: 1.2.3\nArchitecture: all\nDescription: HIDDEN\n"
    stream = BytesIO()
    with tarfile.open(fileobj=stream, mode="w", format=tarfile.USTAR_FORMAT) as archive:
        info = tarfile.TarInfo("./control")
        info.size = len(control)
        archive.addfile(info, BytesIO(control))
    return (b"!<arch>\n" + member(b"debian-binary", b"2.0\n")
            + member(b"control.tar", stream.getvalue()) + member(b"data.tar", bytes(1024)))


def _labview():
    # One RSRC block containing only a LabVIEW 21.0 version record.
    header = struct.pack(">6sH4s4s4I", b"RSRC\r\n", 3, b"LVIN", b"LBVW", 40, 88, 32, 8)
    version = struct.pack(">II", 4, 0x21000000)
    info = struct.pack(">12xIII4s7I", 52, 88, 0, b"vers", 0, 16, 0, 0xffffffff, 0, 0, 0)
    return header + version + header + info


def _elf_link():
    # ELF64 object with a section-name table and a single .gnu_debuglink entry.
    names = b"\0.shstrtab\0.gnu_debuglink\0"
    link = b"HIDDEN\0\0" + struct.pack("<I", 0)
    head = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\2\1\1", 1, 62, 1,
                       0, 0, 64, 0, 64, 0, 0, 64, 3, 1)
    table = struct.pack("<IIQQQQIIQQ", 1, 3, 0, 0, 256, len(names), 0, 0, 1, 0)
    section = struct.pack("<IIQQQQIIQQ", names.index(b".gnu_debuglink"), 1, 0, 0,
                          288, len(link), 0, 0, 4, 0)
    return head + bytes(64) + table + section + names.ljust(32, b"\0") + link


def _unity():
    # Version 29 metadata header with all 31 tables empty.
    return struct.pack("<II", 0xFAB11BAF, 29) + struct.pack("<II", 256, 0) * 31


def cases():
    gpu = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\2\1\1\x33", 1, 190, 1,
                      0, 0, 0, 80, 64, 0, 0, 0, 0, 0)
    pom = (b"<project><modelVersion>4.0.0</modelVersion><groupId>org.example</groupId>"
           b"<artifactId>demo</artifactId><version>1.2.3</version>"
           b"<properties><demo.label>HIDDEN</demo.label></properties></project>")
    return {
        "inspect_model_artifact": (_model(), None, "shape=[2,3]"),
        "inspect_gpu_code_objects": (gpu, None, "sm_80"),
        "inspect_maven_gradle_metadata": (pom, None, "org.example:demo:1.2.3"),
        "inspect_deb_package": (_deb(), None, "demo 1.2.3"),
        "inspect_labview_artifact": (_labview(), None, "LabVIEW 21.0"),
        "inspect_il2cpp_metadata": (_unity(), None, "metadata_version=29"),
        "inspect_elf_debug_link": (_elf_link(), None, "debuglink=present bytes=12"),
    }
