"""Small data-only inputs for typed projections. Never open project or machine logs."""
import plistlib
import hashlib
import struct
import zlib

DETAIL = "inspect_analysis_view"
FLUTTER = ("identify_flutter_build", "inspect_dart_aot")


def pixel(red):
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", 1, 1, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes([0, red, 0, 0, 255]))) + chunk(b"IEND", b""))


EXTENSIONS = {
    "project_android_application_graph": ".apk", "project_apple_application_graph": ".ipa",
    "project_harmony_application_graph": ".hap", "project_managed_application_graph": ".dll",
    **dict.fromkeys(FLUTTER, ".apk"),
    DETAIL: ".dll",
}


def flutter_package():
    """Read-only ELF data with four inert snapshot declarations and no executable code."""
    from ReaFormatChecks import elf_sample
    from ReaPackageChecks import package_sample

    image = bytearray(1024)
    struct.pack_into("<16sHHIQQQIHHHHHH", image, 0, b"\x7fELF\2\1\1", 3, 62, 1, 0, 64, 128,
                     0, 64, 56, 1, 64, 4, 0)
    struct.pack_into("<IIQQQQQQ", image, 64, 1, 4, 0, 0, 0, len(image), len(image), 1)
    symbols = [b"_kDart" + scope + b"Snapshot" + kind
               for kind in (b"Data", b"Instructions") for scope in (b"Vm", b"Isolate")]
    names = b"\0" + b"\0".join(symbols) + b"\0"
    image[400:400 + len(names)] = names
    # String table, dynamic symbol table and non-executable data.
    for i, kind, pos, size, link, width in (
            (1, 3, 400, len(names), 0, 0), (2, 11, 520, 120, 1, 24), (3, 1, 640, 256, 0, 0)):
        struct.pack_into("<IIQQQQIIQQ", image, 128 + i * 64, 0, kind, 2, pos, pos, size,
                         link, 1 if i == 2 else 0, 1 if i == 1 else 8, width)
    for i, symbol in enumerate(symbols):
        offset = 640 + 64 * i
        struct.pack_into("<IBBHQQ", image, 544 + 24 * i, names.index(symbol), 17, 0, 3, offset, 64)
        if i < 2:
            struct.pack_into("<4sqq32s", image, offset, b"\xf5\xf5\xdc\xdc", 60, 3, b"0" * 32)
    engine = elf_sample() + b"\0Dart VM version: 3.4.5 (stable)\0HIDDEN\0"
    return package_sample({"AndroidManifest.xml": b"<manifest/>", "lib/x86_64/libapp.so": bytes(image),
                           "lib/x86_64/libflutter.so": engine})


def cases():
    from ReaInspection import sample
    from ReaManagedChecks import api_sample
    from ReaFormatChecks import elf_sample, macho_sample
    from ReaPackageChecks import package_sample

    # Empty EVTX 3.1 archive. No chunk or record is required to check the header.
    log = bytearray(4096)
    struct.pack_into("<8sQQQIHHHI", log, 0, b"ElfFile\0", 0, 0, 1, 128, 1, 3, 4096, 0)
    struct.pack_into("<I", log, 124, zlib.crc32(log[:120]))
    trace = package_sample({"trace.trace": (
        b'{"version":10,"type":"context-options","browserName":"chromium","options":{}}\n'
        b'{"type":"console","messageType":"log","text":"HIDDEN","args":[],"time":1}\n')})
    shortcut = b"L\0\0\0" + bytes.fromhex("0114020000000000c000000000000046") + bytes(60)
    apk = package_sample({"AndroidManifest.xml": b'<manifest package="example.fixture"><application /></manifest>'})
    ipa = package_sample({"Payload/Demo.app/Info.plist": plistlib.dumps(
        dict(CFBundleIdentifier="example.fixture", CFBundleExecutable="Demo", CFBundlePackageType="APPL"))})
    hap = package_sample({"module.json": b'{"app":{"bundleName":"example.fixture"},"module":{"name":"entry","type":"entry"}}'})
    pe, elf, assembly = sample(), elf_sample(), api_sample()
    flutter = flutter_package()
    return {
        DETAIL: (assembly, None, "Step"),
        "project_managed_application_graph": (assembly, None, "methods=6"),
        "project_android_application_graph": (apk, None, "APK"),
        "project_apple_application_graph": (ipa, None, "IPA"),
        "project_harmony_application_graph": (hap, None, "HAP"),
        "identify_flutter_build": (flutter, None, "Dart VM 3.4.5"),
        "inspect_dart_aot": (flutter, None, "sections=4"),
        "inspect_firmware_architecture_candidates": (elf, None, "x86_64"),
        "inspect_kernel_module": (elf, None, "modinfo=0"),
        "inspect_kernel_build_config": (elf + b"\0Linux version 6.9.3 (fixture) #1\n\0", None, "6.9.3"),
        "compare_web_screenshots": (pixel(0), pixel(255), "changed_pixels=1"),
        "inspect_pe_load_config": (pe, None, "bits=64"),
        "inspect_pe_overlay": (pe + b"HIDDEN", None, "file_size=1542"),
        "inspect_binary_hardening": (pe, None, "构建保护声明"),
        "inspect_native_initializers": (elf, None, "初始化表 · elf"),
        "identify_native_toolchain": (pe, None, "工具链 · "),
        "inspect_elf_unwind_ranges": (elf, None, "total_ranges=0"),
        "inspect_pe_unwind_ranges": (pe, None, "total_entries=0"),
        "inspect_macho_function_starts": (macho_sample(), None, "total_starts=0"),
        "inspect_byte_entropy": (bytes(range(256)) * 4, None, "8.0000 bit/byte"),
        "inspect_windows_shortcut": (shortcut, None, "文件头 76 字节"),
        "inspect_electron_fuses": (pe, None, "架构切片 1"),
        "inspect_evtx_archive": (bytes(log), None, "EVTX 3.1"),
        "inspect_playwright_trace": (trace, None, "console=1"),
    }


# selector -> producer, recorded total, expected declaration on first page.
# Empty, unavailable and populated collections have distinct native outcomes.
SELECTORS = {
    "methods": ("inspect_managed_members", 6, "Demo.Box::Step"),
    "types": ("inspect_managed_members", 5, "<Module>"),
    "fields": ("inspect_managed_members", 1, "Demo.Box::Title"),
    "member_refs": ("inspect_managed_members", 0, ""),
    "exported_types": ("inspect_managed_members", 0, ""),
    "call_edges": ("inspect_managed_members", 0, ""),
    "field_accesses": ("inspect_managed_members", 0, ""),
    "references": ("inspect_managed_artifact", 1, "name=System"),
    "resources": ("inspect_managed_artifact", 1, "name=Demo.Images"),
    "attributes": ("inspect_managed_artifact", 0, ""),
    "occurrences": ("inspect_artifact", 1, "entry_kind="),
    "exports": ("inspect_native_exports", 1, "ExampleExport"),
    "needed": ("inspect_elf_dependencies", 0, ""),
    "go_dependencies": ("inspect_go_binary", 0, ""),
    "rust_packages": ("inspect_rust_binary", None, "COLLECTION_UNAVAILABLE"),
    "nodes": ("inspect_devicetree", 2, "source_index=0"),
    "labview_blocks": ("inspect_labview_artifact", 1, "identifier=vers"),
    "labview_sections": ("inspect_labview_artifact", 1, "block=vers"),
    "tensors": ("inspect_model_artifact", 1, "shape=[2,3]"),
    "code_objects": ("inspect_python_pyc", 1, "name=<module>"),
    "operations": ("inspect_api_contract", 1, "method=get"),
    "entropy_blocks": ("inspect_byte_entropy", 1, "entropy=8"),
    "gpu_objects": ("inspect_gpu_code_objects", 1, "sm_80"),
    "beam_chunks": ("inspect_erlang_beam", 1, "name=AtU8"),
    "il2cpp_sections": ("inspect_il2cpp_metadata", 31, "name=stringLiterals"),
    "signers": ("inspect_apk_signature", 0, ""),
}


def collections(root, inspect, reject):
    import ReaOfficial
    fixtures = ReaOfficial.cases()
    project = root / "p"
    contract = (b'{"openapi":"3.0.0","info":{"title":"Example","version":"1.0.0"},'
                b'"paths":{"/docs":{"get":{"operationId":"sample","responses":{"200":{"description":"OK"}}}}}}')
    (project / "Service/api.json").write_bytes(contract)

    def read(selector, offset=0, total=None):
        key = selector.partition(":")[0]
        producer, expected, marker = SELECTORS[key]
        args = dict(ReaOfficial.arguments(producer), view=DETAIL, query=selector, offset=offset, limit=1)
        source = fixtures[producer][0]
        if key == "operations":
            args["path"], source = "Service/api.json", contract
        label = f"collection-{selector.replace(':','-')}-{offset}"
        if expected is None:
            return reject(label, args, marker)
        if total is None:
            total = expected
        result = inspect(label, args)
        assert result["provider"] == "rea-mcp" and result["official_tool"] == result["view"] == DETAIL, result
        assert result["selector"] == key and result["producer"] == producer and result["path"] == args["path"], result
        assert result["sha256"] == hashlib.sha256(source).hexdigest(), result
        assert (project / args["path"]).read_bytes() == source
        assert (result["offset"], result["effective_limit"], result["total"]) == (offset, 1, total), result
        assert len(result["items"]) == int(offset < total), result
        if offset < total:
            row, = result["items"]
            assert 0 < len(row) <= 240 and marker.casefold() in row.casefold(), result
        if offset + 1 < total:
            assert result["truncated"] and result["next_offset"] == offset + 1, result
        else:
            assert "next_offset" not in result, result
        assert all(word not in str(result) for word in ("Omitted", "HIDDEN", "normalized_result", "ev_", "raw_sha256"))
        return result["items"]

    for selector in SELECTORS:
        read(selector)
    first = read("methods:Step", total=2)
    second = read("methods:Step", 1, total=2)
    assert first != second and not read("methods:Absent", total=0)
    assert read("methods", 6) == []
    args = ReaOfficial.arguments(DETAIL)
    for i, bad in enumerate((dict(query="methods:"), dict(query="references:Sample"), dict(query="unknown"),
                             dict(source={"kind":"inline"}), dict(evidence_id="invalid"), dict(fields=["name"]))):
        reject("bad-selector-" + str(i), dict(args, **bad), "INVALID_ARGUMENT")
    reject("detail-outside", dict(args, path="../q/outside.bin"), "OUT_OF_SCOPE")


def verify(completed):
    labels = {f"rea-collection-{key}-0" for key, (_, total, _) in SELECTORS.items() if total is not None}
    labels.update("rea-collection-methods-" + label for label in ("Step-0", "Step-1", "Absent-0", "6"))
    assert completed.keys() == labels, labels.symmetric_difference(completed)
