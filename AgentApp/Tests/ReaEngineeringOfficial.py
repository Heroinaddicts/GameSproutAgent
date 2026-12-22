"""Small data-only inputs for typed projections. Never open project or machine logs."""
import plistlib
import hashlib
import json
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
    # An inert declaration with a public test name. The graph needs the
    # assembly, its members and the separate P/Invoke observation.
    interop = api_sample(interop=True).replace(b"OmittedSum", b"FixtureSum").replace(
        b"OmittedNative", b"FixtureNative")
    flutter = flutter_package()
    return {
        DETAIL: (assembly, None, "Step"),
        "project_managed_application_graph": (interop, None, "methods=6"),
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
    "unresolved_definitions": ("inspect_managed_members", 0, ""),
    "references": ("inspect_managed_artifact", 1, "name=System"),
    "resources": ("inspect_managed_artifact", 1, "name=Demo.Images"),
    "attributes": ("inspect_managed_artifact", 0, ""),
    "occurrences": ("inspect_artifact", 1, "entry_kind="),
    "exports": ("inspect_native_exports", 1, "ExampleExport"),
    "needed": ("inspect_elf_dependencies", 0, ""),
    "elf_imports": ("inspect_elf_dependencies", 0, ""),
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


def managed_filters(root, inspect, reject):
    from ReaManagedChecks import api_sample

    path = "Service/Filters.dll"
    source = root / "p" / path
    original = api_sample().replace(b"Numbers", b"Filters")
    source.write_bytes(original)
    detail = dict(view=DETAIL, path=path, query="methods:Step", limit=1)
    for key in ("type_names", "declaring_types"):
        for index, value in enumerate(("Demo.Box", [], [None], [""], [" Demo.Box"], ["Demo.Box "],
                                       ["Demo.\nBox"], ["Demo.Box"] * 2, ["T" * 257],
                                       [f"Demo.Type{i}" for i in range(33)])):
            reject(f"invalid-{key}-{index}", dict(detail, **{key: value}), "INVALID_ARGUMENT")
        reject(f"unrelated-{key}", dict(detail, query="references", **{key: ["Demo.Box"]}), "INVALID_ARGUMENT")
    reject("wrong-owner", dict(detail, query="types", declaring_types=["Demo.Box"]), "INVALID_ARGUMENT")
    reject("client-session", dict(detail, sessionId="ui:other"), "INVALID_ARGUMENT")
    for field in ("managed_artifact", "managed_members", "managed_native_boundaries"):
        reject("untrusted-" + field, dict(view="project_managed_application_graph", path=path,
                                          **{field: {"kind": "retained-evidence", "evidence_id": "ev_" + "0" * 64}}),
               "INVALID_ARGUMENT")

    args = dict(detail, type_names=["Demo.Box"], declaring_types=["Demo.Box"])
    first = inspect("typed-first", args)
    second = inspect("typed-second", dict(args, offset=1))
    assert first["next_offset"] == second["offset"] == 1 and "next_offset" not in second
    assert first["total"] == second["total"] == 2 and first["items"] != second["items"]
    assert first["sha256"] == second["sha256"] == hashlib.sha256(original).hexdigest()
    assert not first["cache_hit"] and not second["cache_hit"]
    assert first["evidence_reused"] is False and second["evidence_reused"] is True
    repeated = inspect("typed-cached", dict(args, offset=1))
    assert repeated == dict(second, cache_hit=True, evidence_reused=False)
    for page in (first, second):
        assert page["source_coverage"] == dict(status="complete", filtered=True,
                                               unmatched_type_names=[], unresolved_filter_rows=0), page
        row, = page["items"]
        assert "Demo.Box::Step" in row and "Omitted" not in str(page)

    # Keep the path and byte count constant. A prior projection or retained
    # producer must not answer for the replacement, even on the second page.
    changed = api_sample(updated=True).replace(b"Numbers", b"Filters")
    assert source.read_bytes() == original and changed != original and len(changed) == len(original)
    source.write_bytes(changed)
    after = inspect("typed-changed", dict(args, offset=1))
    assert after["sha256"] == hashlib.sha256(changed).hexdigest()
    assert after["total"] == 2 and after["offset"] == 1 and "next_offset" not in after
    assert len(after["items"]) == 1 and "Demo.Box::Step" in after["items"][0]
    assert after["evidence_reused"] is False and not after["cache_hit"]
    restart = inspect("typed-restart", args)
    assert restart["next_offset"] == 1 and restart["sha256"] == after["sha256"]
    assert restart["evidence_reused"] is True and not restart["cache_hit"]
    old = set(first["items"] + second["items"])
    new = set(restart["items"] + after["items"])
    assert len(new) == 2 and len(old & new) == 1, "expected exactly one changed Step overload"
    assert source.read_bytes() == changed
    source.write_bytes(original)

    # Internal and its nested TypeDef both start at method 6. Only Nested
    # owns that method, and REA uses its exact unqualified metadata name.
    no_match = inspect("typed-wrong-owner", dict(args, declaring_types=["Nested"]))
    assert no_match["total"] == 0 and no_match["items"] == []
    selected = inspect("typed-hidden", dict(detail, query="methods", type_names=["Nested"]))
    stats = {k: selected[k] for k in ("total", "offset", "cache_hit", "evidence_reused")}
    stats["rows"] = len(selected["items"])
    assert selected["total"] == 1 and len(selected["items"]) == 1 and "Nested::HiddenA" in selected["items"][0], stats
    assert selected["evidence_reused"] is False and not selected["cache_hit"], stats
    fields = inspect("typed-field", dict(args, query="fields:Title"))
    assert fields["total"] == 1 and "Demo.Box::Title" in fields["items"][0]
    for key, operation in (("members", "inspect_managed_members"), ("graph", "project_managed_application_graph")):
        args_for_type = dict(path=path, view=operation, type_names=["Demo.Box"], limit=64)
        reject(f"invalid-owner-{key}", dict(args_for_type, declaring_types=["Demo.Box"]), "INVALID_ARGUMENT")
        result = inspect("typed-" + key, args_for_type)
        assert result["official_tool"] == operation and "methods=4" in result["items"] and "fields=1" in result["items"]
        assert all(word not in str(result) for word in ("HiddenA", "Tick", "Omitted", "ev_", "normalized_result"))

    # A single empty MethodDef.Name, keeping every table and heap offset intact.
    incomplete = original.replace(b"HiddenA\0", b"\0iddenA\0")
    assert incomplete != original and len(incomplete) == len(original)
    source.write_bytes(incomplete)
    unresolved = inspect("typed-unresolved", dict(detail, query="unresolved_definitions"))
    assert unresolved["sha256"] == hashlib.sha256(incomplete).hexdigest()
    assert unresolved["total"] == 1 and unresolved["items"] == ["MethodDef · Name=empty-required-name"], unresolved
    assert unresolved["truncated"] and "next_offset" not in unresolved
    assert unresolved["source_coverage"]["status"] == "partial"
    assert all(x not in str(unresolved) for x in ("iddenA", "Omitted", "ev_", "normalized_result"))
    summary = inspect("typed-partial", dict(view="inspect_managed_members", path=path, limit=64))
    assert summary["source_coverage"]["status"] == "partial" and summary["truncated"] and "next_offset" not in summary
    source.write_bytes(original)
    select = dict(path=path, type_names=["Demo.Box", "Demo.Missing"])
    for label, op, extra in (("summary", "inspect_managed_members", {}),
                             ("page", DETAIL, dict(query="methods:Step", limit=1)),
                             ("last", DETAIL, dict(query="methods:Step", limit=1, offset=1))):
        body = inspect("typed-missing-" + label, dict(select, view=op, **extra))
        assert body["source_coverage"] == dict(status="partial", filtered=True,
                                                unmatched_type_names=["Demo.Missing"], unresolved_filter_rows=0)
        assert body["truncated"] and ("next_offset" in body) == (label == "page"), body
        if label != "summary":
            assert body["evidence_reused"] and body["total"] == 2 and "Demo.Box::Step" in body["items"][0]


def go_coverage(project, inspect):
    from ReaPackageChecks import go_samples
    path = "Service/PartialGo.bin"
    # Preserve the record bounds but give REA one unparseable module line.
    (project / path).write_bytes(dict(go_samples())["PE"].replace(b"path\t", b"bad!\t"))
    for view, query in (("packages", ""), ("inspect_go_binary", ""), (DETAIL, "go_dependencies")):
        page = inspect("partial-" + view, dict(view=view, path=path, query=query, limit=64))
        scope = page["source_coverage"]
        assert scope["status"] == "partial" and scope["runtime_dependencies"] == "unknown", page
        assert not scope["filtered"] and page["truncated"] and "next_offset" not in page, page
        assert "OmittedModule" not in str(page) and "bad!" not in str(page)
        if view == DETAIL:
            assert page["total"] == 0 and not page["items"] and page["evidence_reused"]


def damaged_log(header):
    log = bytearray(header)
    struct.pack_into("<H", log, 42, 1)
    struct.pack_into("<I", log, 124, zlib.crc32(log[:120]))
    chunk = bytearray(65536)
    struct.pack_into("<8sQQQQIII", chunk, 0, b"ElfChnk\0", 1, 1, 1, 1, 128, 512, 544)
    # Header checksum is valid, but no record signature at the declared offset.
    struct.pack_into("<I", chunk, 124, zlib.crc32(chunk[:120] + chunk[128:512]))
    return bytes(log + chunk)


def incomplete_listing(package):
    # One byte in the member region is not accounted for by the ZIP directory.
    pos = package.index(b"PK\x01\x02")
    result = bytearray(package[:pos] + b"\0" + package[pos:])
    struct.pack_into("<I", result, len(result) - 6, pos + 1)
    return bytes(result)


def scoped_coverage(project, fixtures, inspect):
    path = "Service/Scoped.bin"
    target = project / path
    evtx = "inspect_evtx_archive"
    empty = fixtures[evtx][0]
    for label, data, expected in (("empty", empty, "complete"), ("damaged", damaged_log(empty), "partial")):
        target.write_bytes(data)
        page = inspect("headers-" + label, dict(path=path, view=evtx, query="diagnostics"))
        scope = page["source_coverage"]
        assert scope["scope"] == "record-headers" and scope["filtered"] and scope["status"] == expected, page
        assert "仅 EVTX 记录头" in page["summary"] and "next_offset" not in page
        assert len(page["items"]) == 1 and page["truncated"] is (expected == "partial")
        assert (page["items"] == ["diagnostics=0"]) is (expected == "complete")
    for op in ("inspect_nuget_nupkg", "inspect_vsix_package"):
        data, _, query = fixtures[op]
        target.write_bytes(incomplete_listing(data))
        for view in (op, "packages"):
            page = inspect("listing-" + op + "-" + view, dict(path=path, view=view, query=query))
            scope = page["source_coverage"]
            assert scope["scope"] == "zip-listing" and scope["filtered"] and scope["status"] == "unknown", page
            assert len(page["items"]) == 1 and query in page["items"][0], page
            assert "仅 ZIP 条目清单" in page["summary"] and "Omitted" not in str(page)
            assert page["truncated"] and "next_offset" not in page


def detail_limits(project, inspect):
    from ReaManagedChecks import api_sample
    path = "Service/Detail.bin"
    target = project / path
    target.write_bytes(api_sample(parameters=25))
    methods = dict(view=DETAIL, path=path, query="methods:Step", limit=2)
    hidden = ["Demo.TokenReader", "Demo.TokenWriter"]
    page = inspect("typed-redacted", dict(methods, type_names=["Demo.Box", *hidden]))
    assert page["source_coverage"]["unmatched_type_names"] == ["[已省略]", "[已省略]"], page
    assert page["source_coverage"]["status"] == "partial" and "未匹配类型 2 项" in page["summary"]
    assert all(name not in str(page) for name in hidden)
    args = inspect("clipped-parameters", dict(methods, type_names=["Demo.Box"]))
    assert args["source_coverage"]["status"] == "complete" and args["total"] == 2, args
    assert args["items"][0].count("i4, ") == 24
    header = json.dumps({"Hidden": {"dtype": "U8", "shape": [1] * 33, "data_offsets": [0, 1]}}).encode()
    target.write_bytes(struct.pack("<Q", len(header)) + header + bytes(1))
    shape = inspect("clipped-shape", dict(view=DETAIL, path=path, query="tensors"))
    assert shape["total"] == 1 and "Hidden" not in str(shape)
    assert shape["items"][0].count("1,") == 32
    for result in (shape, args):
        assert result["truncated"] and "next_offset" not in result and "已截短" in result["summary"], result
        assert "…" in result["items"][0] and len(result["items"][0]) < 240


def managed_graph_scope(inspect, args):
    # Only Demo.Box declares the import. Selecting Nested must hide
    # that declaration without narrowing the assembly-wide boundary counts.
    selected = dict(args, type_names=["Nested"])
    first = inspect("graph-scope", dict(selected, limit=11))
    assert first["next_offset"] == 11 and first["truncated"], first
    assert "methods=1" in first["items"] and "fields=0" in first["items"], first
    tail = inspect("graph-tail", dict(selected, offset=first["next_offset"]))
    assert tail["offset"] == 11 and "next_offset" not in tail, tail
    assert tail["items"][:2] == ["pinvoke_imports=1", "native_implementations=6"], tail
    count = inspect("graph-imports", dict(selected, query="pinvoke_imports"))
    assert count["items"] == ["pinvoke_imports=1"] and "next_offset" not in count, count
    for page in (first, tail, count):
        assert "原生接口计数覆盖程序集" in page["summary"], page
        assert all(word not in str(page) for word in ("FixtureSum", "FixtureNative", "ev_")), page
        assert page["cache_hit"] is False and page["evidence_reused"] is (page is not first), page


def managed_comparison(root, inspect):
    """One changed body, one removed method, a new signature and an unchanged caller."""
    from ReaInspection import managed_sample
    from CheckReaProject import counts
    project = root / "p"
    inputs = {"Service/Left.dll": managed_sample(),
              "Service/Right.dll": managed_sample(answer=b"\x16\x2a", symbol="NextAnswer", identity_method=True)}
    for path, data in inputs.items():
        (project / path).write_bytes(data)
    left, right = inputs
    args = dict(view="compare_managed_members", path=left, other=right, type_names=["Demo.Calculator"], limit=8)
    first = inspect("member-counts", args)
    assert first["offset"] == 0 and first["next_offset"] == 8 and first["truncated"]
    assert first["items"][:2] == [f"{key} SHA-256 {hashlib.sha256(data).hexdigest()}"
                                 for key, data in zip(("基准", "对比"), inputs.values())]
    assert first["items"][2].startswith(".NET")
    expected = dict(unchanged=1, changed=1, added=1, removed=1, unknown=0)
    assert counts(first["items"][3:], expected) == expected, first
    details = inspect("member-details", dict(args, offset=8, limit=64))
    assert details["offset"] == 8 and "next_offset" not in details
    assert not first["cache_hit"] and not details["cache_hit"]
    assert first["evidence_reused"] is False and details["evidence_reused"] is True
    changes = [row.split(" · ") for row in details["items"] if not row.startswith("Coverage ")]
    assert len(changes) == 3 and all(parts[1] == "methods" for parts in changes), details
    assert {parts[0]: parts[2] for parts in changes} == {
        "changed": "Demo.Calculator::Answer", "removed": "Demo.Calculator::LongAnswer",
        "added": "Demo.Calculator::NextAnswer"}, details
    body, = [parts for parts in changes if parts[0] == "changed"]
    assert "cil" in body[3].split(", "), details
    assert all(key not in str(details) for key in ("normalized_result", "ldc.i4", "IL_0000", "ev_", "0x0600"))
    assert all((project / path).read_bytes() == data for path, data in inputs.items())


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
    managed_filters(root, inspect, reject)
    go_coverage(project, inspect)
    scoped_coverage(project, fixtures, inspect)
    detail_limits(project, inspect)
    managed_graph_scope(inspect, ReaOfficial.arguments("project_managed_application_graph"))
    managed_comparison(root, inspect)


def verify(completed):
    labels = {f"rea-collection-{key}-0" for key, (_, total, _) in SELECTORS.items() if total is not None}
    labels.update("rea-collection-methods-" + label for label in ("Step-0", "Step-1", "Absent-0", "6"))
    labels.update("rea-typed-" + key for key in
                  ("first", "second", "cached", "wrong-owner", "hidden", "field", "members", "graph",
                   "unresolved", "changed", "restart"))
    labels.update({"rea-graph-scope", "rea-graph-tail", "rea-graph-imports", "rea-member-counts", "rea-member-details"})
    labels.update("rea-typed-" + label for label in ("partial", "missing-summary", "missing-page", "missing-last"))
    labels.update("rea-partial-" + view for view in ("packages", "inspect_go_binary", DETAIL))
    labels.update({"rea-headers-empty", "rea-headers-damaged", "rea-typed-redacted",
                   "rea-clipped-parameters", "rea-clipped-shape"})
    labels.update("rea-listing-" + op + "-" + view for op in ("inspect_nuget_nupkg", "inspect_vsix_package")
                  for view in (op, "packages"))
    assert completed.keys() == labels, labels.symmetric_difference(completed)
