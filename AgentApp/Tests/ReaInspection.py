"""Read-only REA checks for the desktop's project MCP service, using only inert fixture bytes."""
import hashlib
import json
import os
from pathlib import Path
import platform
import runpy
import struct
import subprocess
import sys
import shutil

import ReaOfficial


SAMPLE = "Service/sample data.bin"
MANAGED = "Service/Calculator.dll"
NEWER = "Service/CalculatorV2.dll"
TAILS = ("OldOnlySuffix", "NewOnlySuffix")
EXTENDED = ("Service/LongBefore.dll","Service/LongAfter.dll")
LOCAL_VIEWS = {"overview", "strings", "sections", "elf_notes",
               "assembly", "types", "references", "fields", "resources", "il", "compare", "wasm", "archive",
               "packages", "catalog", "inventory"}
EXTRA_CASES = {
    "assembly": ("Numbers.dll", "Numbers · Version 1.0.0.0"),
    "references": ("Numbers.dll", "System · Version 4.0.0.0"),
    "fields": ("Numbers.dll", "Demo.Box::Title"),
    "resources": ("Numbers.dll", "Demo.Images"),
    "inspect_pe_resources": ("Resources.exe", "名称 #42"),
    "elf_notes": ("Fixture.elf", "GNU Build ID 12345678"),
    "wasm": ("Demo.wasm", "Type"),
    "archive": ("Files.zip", "notes/Alpha.txt"),
}
ROWS_FILE = "Service/rows.txt"
ROWS = [f"Sample line {i:03d}" for i in range(65)]
LIMIT_CASES = ((None, 20), (1, 1), (64, 64), (65, 64), (100, 64), (2**33, 64))
MARKER = "ReaFixture"
TAIL = "the amber kite"
LONG_LINE = "We walked beside the river. " * 11 + "Then we saw " + TAIL + " above the trees."
IL_PAGES = {
    "methods": {"limit": 2},
    "remaining": {"offset": 2, "limit": 2},
    "filter": {"query": "aLsO"},
    "constant": {"method": "0x06000001"},
    "call": {"method": "0x06000002"},
    "long": {"method": "0x06000003", "limit": 64},
    "tail": {"method": "0x06000003", "offset": 64, "limit": 64},
}


def sample():
    # One read-only PE data section, no code or entry point. The exports name data.
    data = bytearray(1536)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3c, 0x80)
    struct.pack_into("<4sHHIIIHH", data, 0x80, b"PE\0\0", 0x8664, 1, 0, 0, 0, 240, 0x2022)
    struct.pack_into("<H", data, 0x98, 0x20b)
    struct.pack_into("<QII", data, 0xb0, 0x180000000, 4096, 512)
    struct.pack_into("<II", data, 0xd0, 8192, 512)
    struct.pack_into("<I", data, 0x104, 16)
    struct.pack_into("<IIII", data, 0x108, 0x1000, 0x80, 0x1080, 40)
    struct.pack_into("<8sIIII12xI", data, 0x188, b".rdata", 1024, 0x1000, 1024, 512, 0x40000040)
    struct.pack_into("<12xIIIIIII", data, 0x200, 0x1040, 1, 1, 1, 0x1028, 0x102c, 0x1030)
    struct.pack_into("<II", data, 0x228, 0x1140, 0x1050)
    struct.pack_into("<IIIII", data, 0x280, 0x10b0, 0, 0, 0x10d0, 0x10c0)
    for offset in (0x2b0, 0x2c0):
        struct.pack_into("<Q", data, offset, 0x10e0)
    for offset, value in ((0x240,b"example.dll"), (0x250,b"ExampleExport"), (0x2d0,b"fixture.dll"),
                          (0x2e2,b"ExampleImport"), (0x340,b"ReaFixture one\0ReaFixture two\0unrelated sample"),
                          (0x400, LONG_LINE.encode("ascii"))):
        data[offset:offset+len(value)] = value
    return bytes(data)


def managed_sample(*, answer=b"\x1f\x2a\x2a", symbol="LongAnswer", identity_method=False):
    """Small, deterministic CLI metadata and IL in memory. No native or managed entry point."""
    data = bytearray(sample())
    data[0x108:0x188] = bytes(128)  # Clear data directories, keeping the single PE section.
    data[0x200:] = bytes(1024)
    struct.pack_into("<II", data, 0x108 + 14 * 8, 0x1000, 72)  # CLR header directory

    strings = bytearray(b"\0")
    def name(value):
        index = len(strings)
        strings.extend(value.encode("ascii") + b"\0")
        return index

    # ECMA-335 tables, in ascending table order. Two-byte heap and row indexes suffice.
    rows = {0: 1, 1: 1, 2: 2, 6: 3, 32: 1, 35: 1}
    tables = struct.pack("<IBBBBQQ", 0, 2, 0, 0, 1, sum(1 << i for i in rows), 0)
    tables += b"".join(struct.pack("<I", n) for n in rows.values())
    tables += struct.pack("<5H", 0, name("Calculator.dll"), 1, 0, 0)  # Module
    tables += struct.pack("<3H", 6, name("Object"), name("System"))  # TypeRef via AssemblyRef 1
    tables += struct.pack("<I5H", 0, name("<Module>"), 0, 0, 1, 1)
    tables += struct.pack("<I5H", 0x181, name("Calculator"), name("Demo"), 5, 1, 1)
    # Use a runtime-provided method with no RVA to exercise the absent body case.
    rva, flags = (0, 0x1003) if answer is None else (0x1300, 0)
    tables += struct.pack("<I5H", rva, flags, 0x96, name("Answer"), 1, 1)
    tables += struct.pack("<I5H", 0x1310, 0, 0x96, name("AlsoAnswer"), 1, 1)
    tables += struct.pack("<I5H", 0x1320, 0, 0x96, name(symbol), 5 if identity_method else 1, 1)
    tables += struct.pack("<I4HI3H", 0x8004, 1, 0, 0, 0, 0, 0, name("Calculator"), 0)
    tables += struct.pack("<4HI4H", 4, 0, 0, 0, 0, 0, name("mscorlib"), 0, 0)

    # Signatures at heap offsets 1 and (optionally) 5 are static int32 ()
    # and static int32 (int32). Stream offsets are relative to the metadata root.
    signatures = b"\0\x03\x00\x00\x08"
    if identity_method:
        signatures += b"\x04\x00\x01\x08\x08"
    streams = {b"#~": tables, b"#Strings": strings, b"#GUID": bytes(range(16)),
               b"#Blob": signatures}
    header = struct.pack("<4sHHII12sHH", b"BSJB", 1, 1, 0, 12, b"v4.0.30319", 0, len(streams))
    start = len(header) + sum(8 + (len(key) + 4) // 4 * 4 for key in streams)
    body = bytearray()
    for key, value in streams.items():
        header += struct.pack("<II", start + len(body), len(value)) + key + bytes(4 - len(key) % 4)
        body.extend(value)
        body.extend(bytes(-len(value) % 4))
    metadata = header + body
    offset = 0x280
    if len(metadata) > 0x280:
        # Keep the IL at its original RVAs and extend .rdata to the end of its page.
        offset = len(data)
        data.extend(bytes(3072))
        struct.pack_into("<III", data, 0x190, 4096, 0x1000, 4096)
    assert offset + len(metadata) <= len(data)
    struct.pack_into("<IHHIIII", data, 0x200, 72, 2, 5, offset + 0xe00, len(metadata), 1, 0)
    data[offset:offset+len(metadata)] = metadata
    # The default third body spans a full 64-instruction page.
    if answer is not None:
        assert len(answer) <= 15
        data[0x500] = (len(answer) << 2) | 2
        data[0x501:0x501+len(answer)] = answer
    data[0x510:0x517] = b"\x1a\x28\x01\x00\x00\x06\x2a"  # call Answer, ret
    if identity_method:
        data[0x520:0x523] = b"\x0a\x02\x2a"  # tiny header, ldarg.0, ret
    else:
        struct.pack_into("<HHII", data, 0x520, 0x3003, 8, 64 + 3, 0)
        data[0x56c:0x56f] = b"\x1f\x2a\x2a"  # ldc.i4.s 42, ret
    return bytes(data)


def verify_il(pages):
    """The in-memory runner and the actual Qt tool must report the same IL."""
    for label, page in pages.items():
        assert page["ok"] and page["summary"], (label, page)
        offset = {"methods": 2, "long": 64}.get(label)
        assert page.get("next_offset") == offset and page["truncated"] is (offset is not None), page
    methods = pages["methods"]["items"] + pages["remaining"]["items"]
    assert len(methods) == 3
    for index, name in enumerate(("Answer", "AlsoAnswer", "LongAnswer"), 1):
        line = methods[index-1]
        assert line.startswith(f"0x0600000{index}") and "Demo.Calculator::" + name in line, line
    assert pages["filter"]["items"] == methods[1:2]
    assert pages["constant"]["items"] == ["IL_0000: ldc.i4.s 42", "IL_0002: ret"], pages["constant"]
    call, ret = pages["call"]["items"]
    assert call.startswith("IL_0000: call ") and "0x06000001" in call and ret == "IL_0005: ret", call
    assert [line.upper() for line in pages["long"]["items"]] == [f"IL_{i:04X}: NOP" for i in range(64)]
    assert pages["tail"]["items"] == ["IL_0040: ldc.i4.s 42", "IL_0042: ret"], pages["tail"]


def windows_arch():
    return {"arm64": "arm64", "aarch64": "arm64", "amd64": "x64", "x86_64": "x64"}[platform.machine().lower()]


def configure_runtime(root, env, suite, agent):
    if suite == "offline":
        env["AGENTAPP_REA_ROOT"] = str(root / "missing-rea")
        (root / "offline").touch()
        return
    repo = Path(__file__).resolve().parents[2]
    runtime = repo / "runtime/rea"
    if sys.platform == "darwin":
        source = repo / "build-tools/macos"
        runtime = root / "runtime"
        runtime.mkdir()
        shutil.copy2(source / "node/bin/node", runtime / "node")
        shutil.copytree(source / "rea/node_modules", runtime / "node_modules", symlinks=True)
    node = runtime / ("node.exe" if os.name == "nt" else "node")
    assert node.is_file() and (runtime / "node_modules/rea-agents/scripts/rea.mjs").is_file(), runtime
    if os.name == "nt" and suite == "runtime":
        # Use the same offline installation as Setup. Only this fresh tree is mutated later.
        private = root / "runtime"
        assert root.is_absolute() and Path(sys.executable).is_absolute() and not os.path.lexists(private)
        installer = repo / "AgentApp/Tools/REA/install.py"
        child = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
        for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "TMP", "TEMP", "TMPDIR"):
            child[key] = str(root)
        subprocess.run([sys.executable, "-I", "-S", "-B", installer, "--arch", windows_arch(),
                        "--from-runtime", runtime, "--root", private, "--install"],
                       cwd=root, env=child, stdin=subprocess.DEVNULL, check=True)
        assert not (private / "node.exe").samefile(node)
        runtime = private
        # The spelling of the local launcher's path can differ from its final handle path.
        spelling = str(runtime.absolute())
        if spelling == str(runtime.resolve()):
            spelling = "".join(c.swapcase() if c.isascii() else c for c in spelling)
        assert spelling != str(runtime.resolve()) and runtime.samefile(spelling)
        env["AGENTAPP_REA_ROOT"] = spelling
    elif sys.platform == "darwin" or repo not in agent.resolve().parents:
        env["AGENTAPP_REA_ROOT"] = str(runtime)
    # Otherwise test the installed launcher's runtime/rea discovery.
    return runtime


def check_host_catalog(runtime):
    app = Path(__file__).resolve().parents[1]
    node = runtime / ("node.exe" if os.name == "nt" else "node")
    package = runtime / "node_modules/rea-agents"
    if os.name == "nt":
        installer = runpy.run_path(str(app / "Tools/REA/install.py"))
        installer["check_node"](node, windows_arch())
        installer["check_package"](package)
    manifest = json.loads((package / ".codex-plugin/plugin.json").read_bytes())
    assert manifest["name"] == "rea" and manifest["version"] == "7.1.0"
    assert manifest["skills"] == "./skills" and manifest["mcpServers"] == "./.codex-plugin/mcp.json"
    skill, = (package / "skills").glob("*/SKILL.md")
    assert skill.parent.name == "reverse-engineer-anything"
    metadata = skill.read_text("utf-8").split("---", 2)[1].splitlines()
    assert "name: reverse-engineer-anything" in metadata
    assert '  version: "63"' in metadata and "  tool_count: 285" in metadata
    upstream = json.loads((package / manifest["mcpServers"]).read_bytes())["mcpServers"]["rea"]
    assert upstream["command"] == "node" and upstream["args"] == ["./scripts/plugin-mcp-launcher.mjs", "7.1.0"]
    generator = (app / "Modules/ToolRunModule/rea_hosts.mjs").read_text("utf-8")
    env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    result = subprocess.run([node, "--permission", f"--allow-fs-read={package}", "--no-addons",
                             "--no-global-search-paths", "--disallow-code-generation-from-strings",
                             "--input-type=module", "--eval", generator],
                            cwd=package, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            check=True, timeout=25)
    generated = result.stdout.decode("utf-8").splitlines()
    assert generated == ReaOfficial.HOSTS.read_text("utf-8").splitlines(), "REA host declarations diverged"


def prepare(root, env, suite, agent):
    runtime = configure_runtime(root, env, suite, agent)
    (root / "p/Service").mkdir(parents=True)
    (root / "q").mkdir()
    (root / "p" / SAMPLE).write_bytes(sample())
    if suite == "managed-project":
        return  # The caller has already copied the three explicit inputs into p/.
    if suite == "managed":
        ReaOfficial.managed.prepare(root, runtime, agent)
        return
    if suite in ("official", "collections"):
        if suite == "official":
            import ReaDelivery
            check_host_catalog(runtime)
            ReaDelivery.check(runtime, root)
        ReaOfficial.prepare(root)
        return
    (root / "p" / MANAGED).write_bytes(managed_sample())
    (root / "p" / NEWER).write_bytes(managed_sample().replace(b"LongAnswer", b"NextAnswer"))
    if suite == "runtime":
        for path, tail in zip(EXTENDED,TAILS):
            (root/"p"/path).write_bytes(managed_sample(symbol="CommonPrefix"*50+tail))
    from ReaManagedChecks import api_sample
    from ReaFormatChecks import archive_sample, elf_sample, resource_sample
    from ReaPackageChecks import go_samples
    service = root / "p/Service"
    (service / "Numbers.dll").write_bytes(api_sample())
    (service / "Resources.exe").write_bytes(resource_sample())
    (service / "Fixture.elf").write_bytes(elf_sample())
    (service / "Demo.wasm").write_bytes(b"\0asm\1\0\0\0\x01\x04\x01\x60\0\0")
    (service / "Files.zip").write_bytes(archive_sample())
    (root / "p/Service/BuildInfo.bin").write_bytes(dict(go_samples())["PE"])
    (root / "p" / ROWS_FILE).write_bytes("\n".join(ROWS).encode("ascii"))
    (root / "q" / SAMPLE.split("/")[-1]).write_bytes(b"OtherProjectSample")
    with (root / "p/large.bin").open("wb") as large:
        large.truncate(32 * 1024 * 1024 + 1)


def inspection_views():
    return LOCAL_VIEWS | ReaOfficial.views()


def exercise(root, suite, tools, tool_result):
    spec, = tools
    assert spec["name"] == "rea_inspect", spec
    assert "type" not in spec and "namespace" not in spec and spec["description"].strip()
    output = spec["outputSchema"]
    assert output["type"] == "object" and output["additionalProperties"] is True
    expected = dict(ok="boolean", engine="string", view="string", summary="string", items="array",
                    offset="integer", effective_limit="integer", truncated="boolean")
    assert set(output["required"]) == set(expected)
    assert {key: field["type"] for key, field in output["properties"].items()} == expected
    assert output["properties"]["items"]["items"] == {"type": "string"}
    schema = spec["inputSchema"]
    fields = schema["properties"]
    assert schema["required"] == [] and schema["additionalProperties"] is False, schema
    assert set(fields) == {"path", "other", "view", "query", "method", "expected_sha256", "offset", "limit",
                           "type_names", "declaring_types"}, fields
    for key in ("type_names", "declaring_types"):
        names = fields[key]
        assert names["type"] == "array" and names["minItems"] == 1 and names["maxItems"] == 32, names
        assert names["uniqueItems"] is True
        assert names["items"] == {"type": "string", "minLength": 1, "maxLength": 256}, names
    declared = fields["view"]["enum"]
    assert len(declared) == len(set(declared)), declared
    mismatch = set(declared).symmetric_difference(inspection_views())
    assert not mismatch, mismatch
    assert fields["method"]["type"] == "string"
    assert fields["expected_sha256"]["pattern"] == "^[a-f0-9]{64}$"
    managed_sha = hashlib.sha256(managed_sample()).hexdigest()
    assert fields["offset"]["type"] == "integer" and fields["offset"]["minimum"] == 0
    assert fields["offset"]["maximum"] == 32 * 1024 * 1024
    assert fields["view"]["default"] == "overview" and fields["query"]["maxLength"] == 128
    limit = fields["limit"]
    assert (limit["type"], limit["minimum"], limit["default"]) == ("integer", 1, 20), limit
    assert "maximum" not in limit and "64" in limit["description"], limit

    def inspect(label, args, failed=False):
        return tool_result("rea-" + label, args, failed)

    outside = root / "q/sample data.bin"
    def reject(label, args, code):
        error = inspect(label, args, True)
        assert error["ok"] is False and error["code"] == code and error["message"], (label, code, error)
        assert "OtherProjectSample" not in str(error)

    if suite == "official":
        ReaOfficial.exercise(root, inspect, reject)
        return
    if suite == "managed":
        assert all(key in fields["other"]["description"] for key in
                   (*ReaOfficial.managed.VIEWS, "native_observations", "decompiler", "methods", "UTF-8", "4 MiB"))
        ReaOfficial.managed.exercise(root, inspect, reject)
        return
    if suite == "collections":
        import ReaEngineeringOfficial
        ReaEngineeringOfficial.collections(root, inspect, reject)
        return

    reject("sensitive", {"path":"Service/.env"}, "OUT_OF_SCOPE")
    reject("private", {"path":"wallet.db"}, "OUT_OF_SCOPE")
    (root / "p/Service/linked.bin").hardlink_to(outside)
    reject("linked", {"path":"Service/linked.bin"}, "UNREADABLE")
    reject("parent", {"path":"../q/sample data.bin"}, "OUT_OF_SCOPE")
    reject("absolute", {"path":outside.as_posix()}, "OUT_OF_SCOPE")
    reject("directory", {"path":"Service"}, "UNREADABLE")
    reject("large", {"path":"large.bin"}, "SIZE_LIMIT")
    reject("missing-path", {}, "INVALID_ARGUMENT")
    for i, fields in enumerate(({"view":"unknown"}, {"query":123}, {"query":"a"*129}, {"unexpected":True})):
        reject("invalid-" + str(i), dict(path=SAMPLE, **fields), "INVALID_ARGUMENT")
    for i, value in enumerate((0, -1, True, "50", 1.5, None)):
        reject(f"bad-limit-{i}", {"path":SAMPLE, "limit":value}, "INVALID_ARGUMENT")
    for i, value in enumerate(("Answer", "0x02000001", "0x06000", "0x0600000G", 1, None)):
        reject(f"bad-method-{i}", {"path":MANAGED, "view":"il", "method":value, "expected_sha256":managed_sha}, "INVALID_ARGUMENT")
    for i, value in enumerate((-1, 33554433, True, "1", 1.5, None)):
        reject(f"bad-offset-{i}", {"path":MANAGED, "view":"il", "offset":value}, "INVALID_ARGUMENT")
    reject("missing-sha", {"path":MANAGED, "view":"il", "method":"0x06000001"}, "INVALID_ARGUMENT")
    reject("extra-sha", {"path":MANAGED, "view":"il", "expected_sha256":managed_sha}, "INVALID_ARGUMENT")
    reject("other-method", {"path":MANAGED, "view":"strings", "method":"0x06000001",
                           "expected_sha256":managed_sha}, "INVALID_ARGUMENT")
    reject("missing-compare", {"path":MANAGED, "view":"compare"}, "INVALID_ARGUMENT")
    reject("extra-compare", {"path":MANAGED, "view":"types","other":NEWER}, "INVALID_ARGUMENT")
    reject("outside-compare", {"path":MANAGED, "view":"compare","other":"../q/other.dll"}, "OUT_OF_SCOPE")
    reject("catalog-file", {"view":"catalog", "path":SAMPLE}, "INVALID_ARGUMENT")
    reject("inventory-file", {"view":"inventory", "other":SAMPLE}, "INVALID_ARGUMENT")
    if suite == "runtime":
        catalog = inspect("catalog", {"view":"catalog","limit":8})
        assert catalog["next_offset"] == 8 and catalog["official_tools"] == 285 and catalog["official_groups"] == 19, catalog
        assert catalog["available_views"] == catalog["total"] == len(LOCAL_VIEWS) == 16
        more = inspect("catalog-more", {"view":"catalog","offset":8})
        assert not more["truncated"] and "next_offset" not in more
        assert {x.split(" · ")[0] for x in catalog["items"] + more["items"]} == LOCAL_VIEWS
        index = inspect("inventory", {"view":"inventory","query":"compare_managed_members"})
        assert index["items"] == ["managed · compare_managed_members"], index
        assert index["platform_hidden"] == len(ReaOfficial.HIDDEN)
        assert index["callable"] == ["compare_managed_members"]
        cap = index["capabilities"]["compare_managed_members"]
        assert cap["callable"] and cap["host_supported"] and cap["channel"] == "preview"
        diff = {"view":"compare","path":MANAGED,"other":NEWER}
        long_diff = dict(view="compare", path=EXTENDED[0], other=EXTENDED[1])
        clipped = inspect("diff-extended",long_diff)
        assert clipped["truncated"] and clipped["directions"]==["removed","added"], clipped
        before, after = clipped["items"]
        assert before==after and len(before)==240 and "CommonPrefix" in before, clipped
        for i, tail in enumerate(TAILS):
            hit = inspect(f"diff-tail-{i}",dict(long_diff, query=tail))
            assert hit["directions"]==[("removed","added")[i]] and len(hit["items"])==1, hit
            assert tail in hit["items"][0] and TAILS[1-i] not in hit["items"][0], hit
            page = inspect(f"diff-clipped-{i}",dict(long_diff,offset=i,limit=1))
            assert page["items"]==[before] and page["directions"]==hit["directions"], page
        first = inspect("diff",diff)
        assert first["cache_hit"] is False and first["other"] == NEWER and "LongAnswer" in first["items"][0]
        assert "NextAnswer" in first["items"][1], first
        assert first["directions"] == ["removed","added"], first
        cached = inspect("diff-again",diff)
        assert cached["cache_hit"] and cached["directions"] == first["directions"] and cached["items"] == first["items"]
        for offset, direction in enumerate(("removed","added")):
            delta = inspect(f"delta-{offset}",dict(diff,offset=offset,limit=1))
            assert delta["items"] == first["items"][offset:offset+1] and delta["directions"] == [direction], delta
        reverse = inspect("reverse",dict(diff,path=NEWER,other=MANAGED))
        assert not reverse["cache_hit"] and "NextAnswer" in reverse["items"][0], reverse
        assert reverse["directions"] == ["removed","added"] and "LongAnswer" in reverse["items"][1], reverse
        # Same size and path are insufficient to recognize a cache hit.
        (root / "p" / NEWER).write_bytes(managed_sample())
        fresh = inspect("diff-fresh",diff)
        assert not fresh["cache_hit"] and not fresh["items"] and fresh["directions"] == [], fresh
        (root / "p" / NEWER).unlink()
        reject("diff-gone",diff,"UNREADABLE")
        (root / "p" / NEWER).write_bytes(managed_sample().replace(b"LongAnswer", b"NextAnswer"))
        part = inspect("non-il-page",{"view":"strings","path":ROWS_FILE,"limit":4,"offset":3})
        assert part["items"] == ROWS[3:7] and part["next_offset"] == 7
        types = inspect("types",{"path":MANAGED,"view":"types","query":"calculator"})
        assert "Demo.Calculator" in types["items"][0]
        package = inspect("packages", {"path":"Service/BuildInfo.bin","view":"packages"})
        assert package["items"] == ["Go compiler · go1.24.2", "PE · amd64 · 64-bit"], package
        assert package["source_coverage"]["status"] == "complete"
        assert package["source_coverage"]["runtime_dependencies"] == "unknown"
        for view, (name, expected) in EXTRA_CASES.items():
            evidence = inspect(view, {"path":"Service/" + name, "view":view})
            assert evidence["view"] == view and any(expected in line for line in evidence["items"]), evidence
            assert "OmittedResource" not in str(evidence) and "DATAONLY" not in str(evidence)
            if view in ("assembly", "references", "resources"):
                assert evidence["provider"] == "rea-mcp" and evidence["official_tool"] == "inspect_managed_artifact"
                assert evidence["source_coverage"]["status"] == "complete"
                if view == "assembly":
                    assert "Assembly Numbers · Version 1.0.0.0 · Culture neutral" in evidence["items"]
                if view == "references":
                    assert evidence["evidence_reused"]
                    assert evidence["items"] == ["0x23000001 System · Version 4.0.0.0 · Culture neutral"]
                if view == "resources":
                    assert evidence["items"] == ["0x28000001 public Demo.Images · embedded"]
        assert inspect("sections",{"path":SAMPLE,"view":"sections"})["items"]
        pages = {}
        for label, options in IL_PAGES.items():
            args = {"path":MANAGED, "view":"il", **options}
            if "method" in args:
                args["expected_sha256"] = pages["methods"]["sha256"]
            if label == "constant":
                args["query"] = "must not hide instructions"
            page = inspect("il-" + label, args)
            assert page["view"] == "il" and page["path"] == MANAGED and page["engine"] == "REA", page
            assert page["sha256"] == managed_sha and page.get("method") == args.get("method"), page
            assert page["offset"] == args.get("offset", 0) and page["effective_limit"] == args.get("limit", 20), page
            pages[label] = page
        verify_il(pages)
        reject("native", {"path":SAMPLE, "view":"il"}, "UNSUPPORTED_FORMAT")
        stale = dict(path=MANAGED,view="il",method="0x06000003",expected_sha256=pages["methods"]["sha256"])
        source = root/"p"/MANAGED
        try:
            source.write_bytes(managed_sample().replace(b"LongAnswer",b"NextAnswer"))
            reject("stale-method",stale,"VERSION_CHANGED")
        finally:
            source.write_bytes(managed_sample())
        reject("unknown-method", dict(stale,method="0x06000004"), "METHOD_NOT_FOUND")
        # One more row than the cap distinguishes a genuinely bounded page from a short file.
        for requested, effective in LIMIT_CASES:
            args = {"path":ROWS_FILE, "view":"strings"}
            if requested is not None:
                args["limit"] = requested
            result = inspect(f"page-{requested}", args)
            assert result["ok"] is True and result["effective_limit"] == effective, result
            assert result["items"] == ROWS[:effective] and result["truncated"] is True, result
        for view, token in (("overview", hashlib.sha256(sample()).hexdigest()), ("strings", MARKER),
                            ("inspect_pe_imports","fixture.dll!ExampleImport"), ("inspect_native_exports","ExampleExport")):
            args = {"path":SAMPLE}
            if view != "overview":
                args["view"] = view
            if view == "strings":
                args.update(query=MARKER.lower(), limit=1)
            result = inspect(view, args)
            assert result["ok"] is True and result["path"] == SAMPLE and result["view"] == view, result
            assert result["engine"] == "REA" and "rea-agents 7.1.0" in result["summary"], result
            items = result["items"]
            assert isinstance(items, list) and all(isinstance(line, str) for line in items), result
            assert any(token in line for line in items) and type(result["truncated"]) is bool, result
            if view == "strings":
                assert items == [MARKER + " one"] and result["truncated"], result
        # A single matching row, below the row limit. Only clipping the row can set truncated.
        assert LONG_LINE.index(TAIL) > 240
        result = inspect("tail", {"path":SAMPLE, "view":"strings", "query":TAIL.upper()})
        assert result["ok"] is True and result["engine"] == "REA" and result["truncated"] is True, result
        assert result["path"] == SAMPLE and result["view"] == "strings", result
        snippet, = result["items"]
        assert TAIL in snippet and snippet in LONG_LINE and len(snippet) <= 240, result
        if os.name == "nt":
            # Same version, size and timestamp. A nested SDK source is outside
            # the entry-point pins. Both discovery and the hot page must stop.
            dependency = root / "runtime/node_modules/rea-agents/dist/domain/printableAscii.js"
            assert dependency.resolve().is_relative_to(root.resolve()) and dependency.stat().st_nlink == 1
            original = dependency.read_bytes()
            stat = dependency.stat()
            try:
                dependency.write_bytes(bytes([original[0] ^ 1]) + original[1:])
                os.utime(dependency, ns=(stat.st_atime_ns, stat.st_mtime_ns))
                reject("changed-sdk", {"path":SAMPLE, "view":"strings", "query":TAIL.upper()}, "REA_UNAVAILABLE")
                reject("changed-index", {"view":"inventory"}, "REA_UNAVAILABLE")
            finally:
                dependency.write_bytes(original)
            restored = inspect("restored-sdk", {"path":SAMPLE, "view":"strings", "query":TAIL.upper()})
            assert not restored["cache_hit"] and restored["items"] == result["items"]
            # An extra name outside the watched tree can leave directory
            # notifications silent. Only touch this fixture's private copy.
            alias = root / "outside-runtime.js"
            hot = {"path": SAMPLE, "view": "strings", "query": TAIL.upper()}
            os.link(dependency, alias)
            try:
                assert alias.samefile(dependency) and dependency.stat().st_nlink == 2
                reject("linked-sdk", hot, "REA_UNAVAILABLE")
                alias.write_bytes(bytes([original[0] ^ 1]) + original[1:])
                os.utime(alias, ns=(stat.st_atime_ns, stat.st_mtime_ns))
                alias.unlink()
                assert dependency.stat().st_nlink == 1
                reject("linked-sdk-changed", hot, "REA_UNAVAILABLE")
            finally:
                alias.unlink(missing_ok=True)
                dependency.write_bytes(original)
            unlinked = inspect("unlinked-sdk", hot)
            assert not unlinked["cache_hit"] and unlinked["items"] == result["items"]
    else:
        reject("missing", {"path":SAMPLE}, "REA_UNAVAILABLE")
        # A package-shaped project directory cannot replace the missing host runtime.
        decoy = root / "p/runtime/rea"
        package = decoy / "node_modules/rea-agents"
        (package / "scripts").mkdir(parents=True)
        (decoy / ("node.exe" if os.name == "nt" else "node")).touch()
        (package / "scripts/rea.mjs").touch()
        (package / "package.json").write_text('{"name":"rea-agents","version":"7.1.0"}', encoding="utf-8")
        reject("project-runtime", {"view":"inventory"}, "REA_UNAVAILABLE")
    assert outside.read_bytes() == b"OtherProjectSample" and (root / "p" / SAMPLE).read_bytes() == sample()
    assert (root / "p" / MANAGED).read_bytes() == managed_sample()


def verify(suite, completed, root):
    if suite == "managed":
        ReaOfficial.managed.verify(completed, root)
        return
    if suite == "collections":
        import ReaEngineeringOfficial
        ReaEngineeringOfficial.verify(completed)
        return
    if suite == "official":
        ReaOfficial.verify(completed)
        return
    successful = completed.keys()
    expected = set()
    if suite == "runtime":
        expected = {"rea-overview", "rea-strings", "rea-inspect_pe_imports", "rea-inspect_native_exports", "rea-tail"}
        expected.update("rea-" + suffix for suffix in ("catalog","catalog-more","inventory","diff","diff-again",
                                                        "reverse","delta-0","delta-1","diff-fresh","non-il-page","types","sections","packages"))
        expected.update({"rea-diff-extended","rea-diff-tail-0","rea-diff-tail-1",
                         "rea-diff-clipped-0","rea-diff-clipped-1"})
        expected.update("rea-" + view for view in EXTRA_CASES)
        if os.name == "nt":
            expected.update({"rea-restored-sdk", "rea-unlinked-sdk"})
        expected.update(f"rea-page-{requested}" for requested, _ in LIMIT_CASES)
        expected.update(f"rea-il-{label}" for label in IL_PAGES)
    assert successful == expected, (expected - successful, successful - expected)
