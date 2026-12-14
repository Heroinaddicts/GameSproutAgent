"""Deterministic local files for the official REA summary projections."""

import struct


def cases():
    from ReaFormatChecks import archive_sample, elf_sample, resource_sample
    from ReaInspection import managed_sample, sample
    from ReaPackageChecks import go_samples

    pe, elf = sample(), elf_sample()

    # BAML document delimiters and one BEAM module atom, with no payload.
    baml = (struct.pack("<I", 12) + "MSBAML".encode("utf-16le") +
            b"\0\0\x60\0" * 3 + b"\x01" + bytes(6) + b"\x02")
    beam = b"FOR1\0\0\0\x14BEAMAtU8\0\0\0\x08\0\0\0\x01\x03foo"
    contract = b'{"openapi":"3.0.0","info":{"title":"Demo","version":"1.0.0"},"paths":{}}'
    # Fixed empty-module fixture. Do not compile, load or execute the input.
    pyc = bytes.fromhex(
        "a70d0d0a000000000000000000000000630000000000000000000000000100000000000000"
        "f308000000800000005007210029014ea9007201000000f300000000da0a66697874757265"
        "2e7079da083c6d6f64756c653e7204000000010000007305000000f3030101017202000000"
    )
    return {
        "inspect_artifact": (pe, None, "PE"),
        "compare_artifacts": (pe, managed_sample(), "未变"),
        "inspect_pe_imports": (pe, None, "ExampleImport"),
        "inspect_native_exports": (pe, None, "ExampleExport"),
        "inspect_pe_resources": (resource_sample(), None, "1033"),
        "inspect_pe_certificates": (pe, None, "证书条目"),
        "inspect_elf_notes": (elf, None, "12345678"),
        "inspect_elf_dependencies": (dict(go_samples())["ELF"], None, "amd64"),
        "inspect_dwarf_units": (elf, None, "编译单元"),
        "inspect_rust_binary": (pe, None, "rustc"),
        "inspect_api_contract": (contract, None, "3.0.0"),
        "inspect_apk_signature": (archive_sample(), None, "v1"),
        "inspect_python_pyc": (pyc, None, "3.11"),
        "inspect_baml": (baml, None, "DocumentStart"),
        "inspect_erlang_beam": (beam, None, "foo"),
    }
