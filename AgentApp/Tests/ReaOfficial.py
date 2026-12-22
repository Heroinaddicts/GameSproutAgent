"""End-to-end checks for the fixed official operations behind rea_inspect."""
from collections import Counter
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import platform
import re
import sys
from DesktopFixture import GUIDANCE_TOOLS
import ReaEngineeringOfficial as engineering
import ReaDelivery
import CheckReaManaged as managed


PAIRS = {"compare_artifacts", "compare_managed_members", "compare_web_screenshots"}
SETTINGS = "inspect_analysis_settings"
DESKTOP = "inspect_desktop_application"
OCI = "inspect_oci_image_layout"
DIRECTORIES = (DESKTOP, OCI)
PAGE = 16
HOSTS = Path(__file__).resolve().parents[1] / "Modules/Shared/ReaHosts.def"
if sys.platform == "win32":
    SUPPORTED = {"Windows", "MacWindows", "LinuxWindows"}
elif sys.platform == "darwin":
    SUPPORTED = {"Mac", "MacWindows", "MacLinux"}
else:
    SUPPORTED = {"Linux", "LinuxWindows", "MacLinux"}
    if platform.machine().lower() in {"x86_64", "amd64"}:
        SUPPORTED.add("LinuxX64")
HIDDEN = {name for name, hosts in re.findall(r"^REA_HOST\((\w+), (\w+)\)$",
                                             HOSTS.read_text("utf-8"), re.MULTILINE)
          if hosts not in SUPPORTED}
EXTRA = {"chinese", "unavailable", "skill-only", "index-only", "guide-unavailable", "repeat", "first", "next",
         "filtered", "changed", "pair-repeat", "pair-changed", SETTINGS + "-repeat"}
EXTRA.update(f"{key}-{offset}" for key, total in (("host", 285 - len(HIDDEN)), ("all", 285))
             for offset in range(0, total, PAGE))
EXTRA.update("platform-" + name for name in HIDDEN)
EXTRA.update("native-" + view for view in GUIDANCE_TOOLS)
EXTRA.update(view + suffix for view in DIRECTORIES for suffix in ("-repeat", "-changed"))
EXTRA.update(ReaDelivery.CASES)


def oci_layout():
    """One image, no layers. The two blobs have real content digests and sizes."""
    files = {"oci-layout": b'{"imageLayoutVersion":"1.0.0"}'}

    def blob(kind, obj):
        data = json.dumps(obj, separators=(",", ":")).encode()
        digest = hashlib.sha256(data).hexdigest()
        files["blobs/sha256/" + digest] = data
        return {"mediaType": f"application/vnd.oci.image.{kind}.v1+json",
                "digest": "sha256:" + digest, "size": len(data)}

    config = blob("config", {"architecture": "amd64", "os": "linux",
                             "rootfs": {"type": "layers", "diff_ids": []}})
    manifest = blob("manifest", {"schemaVersion": 2, "config": config, "layers": []})
    index = {"schemaVersion": 2, "manifests": [manifest], "annotations": {"demo": "HIDDEN"}}
    files["index.json"] = json.dumps(index, separators=(",", ":")).encode() + b"\n"
    return files


@lru_cache(maxsize=1)
def cases():
    # Every callable ID must have an independent end-to-end sample. Import
    # lazily because some fixture generators reuse ReaInspection helpers.
    import ReaCoreOfficial
    import ReaManagedOfficial
    import ReaMetadataOfficial
    import ReaFormatOfficial
    import ReaDeclarationOfficial
    import ReaCacheOfficial
    from ReaInspection import sample, managed_sample

    fixtures = {
        SETTINGS: (None, None, "运行参数"),
        DESKTOP: ({"App.exe": sample(), "Demo.dll": managed_sample()}, None, ".NET"),
        OCI: (oci_layout(), None, "OCI 1.0.0"),
    }
    for source in (ReaCoreOfficial, ReaManagedOfficial, ReaMetadataOfficial,
                   ReaFormatOfficial, ReaDeclarationOfficial, ReaCacheOfficial, engineering):
        batch = source.cases()
        assert fixtures.keys().isdisjoint(batch), source
        fixtures.update(batch)
    paired = {key for key, (_, other, _) in fixtures.items() if other is not None}
    assert paired == PAIRS, paired.symmetric_difference(PAIRS)
    return fixtures


def arguments(view):
    args = {"view": view, "limit": 64}
    if view == SETTINGS:
        return args
    suffix = "" if view in DIRECTORIES else engineering.EXTENSIONS.get(view, ".bin")
    args["path"] = f"Service/{view}{suffix}"
    if view in PAIRS:
        args["other"] = f"Service/{view}-other.bin"
    return args


def views():
    # Assembly + JSON operations have their own native material and UI suite.
    static = cases().keys()
    assert static.isdisjoint(managed.VIEWS)
    return static | managed.VIEWS


def prepare(root):
    for view, (data, other, _) in cases().items():
        args = arguments(view)
        if view == SETTINGS:
            continue
        if view in DIRECTORIES:
            for name, contents in data.items():
                target = root / "p" / args["path"] / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(contents)
            continue
        (root / "p" / args["path"]).write_bytes(data)
        if other is not None:
            (root / "p" / args["other"]).write_bytes(other)
    (root / "q/outside.bin").write_bytes(b"OtherProjectSample")


def check_projection(reply, args, data, other, expected):
    view = args["view"]
    assert reply["ok"] is True and reply["engine"] == "REA" and reply["official_tool"] == view, reply
    assert reply["provider"] == "rea-mcp" and type(reply["cache_hit"]) is bool, reply
    assert reply["view"] == view and view in reply["summary"], reply
    assert reply.get("other") == args.get("other"), reply
    assert reply["offset"] == 0 and reply["effective_limit"] == 64, reply
    rows = reply["items"]
    assert 0 < len(rows) <= 64 and all(isinstance(text, str) and len(text) <= 240 for text in rows), reply
    assert any(expected in row for row in rows), (view, expected, reply)
    if view == "inspect_pe_resources":
        assert "类型 #10 · 名称 #42 · 语言 #1033 · 8 字节" in rows, rows
        assert "DATAONLY" not in str(reply) and "payload" not in str(reply)
    if view == "project_managed_application_graph":
        from CheckReaProject import counts
        graph = counts(rows[2:13], ("graph_nodes", "graph_edges", "assemblies", "modules", "types",
                                    "methods", "fields", "calls", "field_accesses", "pinvoke_imports",
                                    "native_implementations"))
        assert graph["assemblies"] == graph["modules"] == graph["pinvoke_imports"] == 1, graph
        assert graph["methods"] == graph["native_implementations"] == 6 and graph["fields"] == 1, graph
        assert graph["graph_nodes"] > 0 and graph["graph_edges"] > 0
        assert any("FixtureSum" in row for row in rows[13:]), rows
        assert "ev_" not in str(reply) and "evidence_links" not in str(reply)
    if view == "recover_protobuf_descriptors":
        assert any("顶层消息 1" in line for line in rows), rows
    if view == "inspect_firmware_architecture_candidates":
        assert not reply["truncated"] and "next_offset" not in reply
        assert rows == [
            "SHA-256 " + hashlib.sha256(data).hexdigest(),
            f"ELF · total_valid_headers=1 · coverage=complete · {len(data)}/{len(data)} 字节",
            "cpu_family=x86_64 · elf_class=64 · byte_order=little · count=1",
        ]
    if view == "identify_flutter_build":
        assert reply["truncated"] and "next_offset" not in reply
        assert rows[1:] == ["Flutter · abi_count=1 · 有效应用 ELF 头 1 · coverage=partial", "Dart VM 3.4.5"]
    if view == "inspect_dart_aot":
        assert not reply["truncated"] and "next_offset" not in reply
        assert rows[1:] == ["Dart AOT · 单个 ABI · coverage=complete", "sections=4",
                            "version_candidates=1", "快照版本标识来源数 2 · 未映射 SDK 版本"]
    if view in engineering.FLUTTER:
        assert rows[0] == "SHA-256 " + hashlib.sha256(data).hexdigest()
        assert all(marker not in str(reply) for marker in (
            "libapp.so", "libflutter.so", "_kDart", "Dart VM version:", "(stable)", "string_pool", "0" * 32))
    if view == SETTINGS:
        assert "path" not in reply and reply["cache_hit"] is False, reply
        assert not re.search(r"SHA|[0-9a-f]{64}", str(reply), re.IGNORECASE), reply
    else:
        assert reply["path"] == args["path"], reply
        if view == engineering.DETAIL:
            assert reply["sha256"] == hashlib.sha256(data).hexdigest() and len(rows) == 6, reply
        elif view in DIRECTORIES:
            assert reply["cache_hit"] is False, reply
            assert re.fullmatch(r"目录 SHA-256 [0-9a-f]{64}", rows[0]), rows
        else:
            hashes = [hashlib.sha256(content).hexdigest() for content in (data, other) if content is not None]
            for index, digest in enumerate(hashes):
                assert index < len(rows) and "SHA-256" in rows[index] and digest in rows[index].lower(), (view, digest, rows)
    # Inert canaries are present in resource data, modules, manifest fields
    # and metadata. They may not leak through the live or saved receipt.
    for marker in ("HIDDEN", "Omitted", "dummy.proto", "normalized_result", "structuredContent"):
        assert marker not in str(reply), (view, marker)


def exercise_directory(project, run, reject, args, original):
    view = args["view"]
    directory = project / args["path"]
    files, other, marker = cases()[view]
    assert {p.relative_to(directory).as_posix(): p.read_bytes()
            for p in directory.rglob("*") if p.is_file()} == files, view
    repeated = run(view + "-repeat", args)
    check_projection(repeated, args, files, other, marker)
    assert repeated["items"][0] == original[0], repeated

    # Keep file names, lengths and the recognized format identical. Even a
    # change outside the displayed metadata must affect the directory digest.
    name = "App.exe" if view == DESKTOP else "index.json"
    before = files[name]
    changed = before.replace(b"ReaFixture", b"ReaChanged") if view == DESKTOP else before[:-1] + b" "
    assert changed != before and len(changed) == len(before)
    try:
        (directory / name).write_bytes(changed)
        fresh = run(view + "-changed", args)
        check_projection(fresh, args, files, other, marker)
        assert fresh["items"][0] != original[0], fresh
    finally:
        (directory / name).write_bytes(before)

    reject("official-" + view + "-root", dict(args, path="."), "OUT_OF_SCOPE")
    reject("official-" + view + "-file", dict(args, path=args["path"] + "/" + name), "INVALID_DIRECTORY")
    forbidden = directory / ".env"
    assert not forbidden.exists()
    try:
        forbidden.write_bytes(b"HIDDEN")
        reject("official-" + view + "-excluded", args, "OUT_OF_SCOPE")
    finally:
        forbidden.unlink(missing_ok=True)


def inventory(run, prefix, total):
    """Walk every page of the real catalog, independently of the UI's labels."""
    from ReaInspection import LOCAL_VIEWS
    rows = {}
    for offset in range(0, total, PAGE):
        args = dict(view="inventory", offset=offset, limit=PAGE)
        if prefix == "all":
            args["query"] = "all:"
        page = run(f"{prefix}-{offset}", args)
        assert page["total"] == total and page["platform_hidden"] == 285 - total
        assert page["official_tools"] == 285 and page["official_groups"] == 19
        assert page["available_views"] == len(LOCAL_VIEWS) == 16
        assert page["callable_tools"] == len(views()) and "cache_hit" not in page
        end = min(total, offset + PAGE)
        assert page["offset"] == offset and len(page["items"]) == end - offset
        assert page["truncated"] is (end < total)
        assert page.get("next_offset") == (end if end < total else None)
        ids = [item.split(" · ")[1] for item in page["items"]]
        assert len(ids) == len(set(ids)) and rows.keys().isdisjoint(ids)
        assert set(ids) == page["capabilities"].keys()
        assert page["callable"] == [name for name in ids if name in views()]
        for name in ids:
            cap = page["capabilities"][name]
            assert cap["host_supported"] is (name not in HIDDEN), name
            assert cap["scope"].strip() and cap["description"].strip(), name
            assert cap["callable"] is (name in views()), name
            if name in views():
                assert cap["channel"] == "preview" and cap["input"], name
            else:
                assert "input" not in cap and cap["channel"] in {"native-mcp", "skill", "index"}, name
                status = {"native-mcp": "native-mcp-only", "skill": "skill-only", "index": "index-only"}
                if name in HIDDEN:
                    assert cap["channel"] == "index" and cap["status"] == "platform-unavailable", name
                else:
                    assert cap["status"] == status[cap["channel"]], name
            rows[name] = cap
    assert len(rows) == total
    assert {name for name, cap in rows.items() if cap["channel"] == "native-mcp"} == GUIDANCE_TOOLS
    return rows


def exercise(root, inspect, reject):
    def run(label, args):
        return inspect("official-" + label, args)

    fixtures = cases()
    count = len(views())
    local = inventory(run, "host", 285 - len(HIDDEN))
    complete = inventory(run, "all", 285)
    assert list(local) == [name for name in complete if name not in HIDDEN]
    assert all(local[name] == complete[name] for name in local)
    if sys.platform == "win32":
        totals = Counter(cap.get("status", "preview") for cap in complete.values())
        assert totals == {"preview": 64, "native-mcp-only": 3, "skill-only": 21,
                          "index-only": 177, "platform-unavailable": 20}, totals
        for name in ("trace_web_module_imports", "decode_interface_builder"):
            assert local[name]["channel"] == "skill", name
    for name in sorted(HIDDEN):
        page = run("platform-" + name, dict(view="inventory", query="all:" + name))
        assert page["platform_hidden"] == 0 and name not in page["callable"]
        assert page["capabilities"][name] == complete[name]
        if name == "inspect_macho":
            sibling = "inspect_macho_function_starts"
            assert page["capabilities"][sibling] == local[sibling]
        reject("platform-" + name, {"view": name}, "INVALID_ARGUMENT")
    query = {"view": "inventory", "query": "available:", "limit": PAGE}
    listed = []
    for offset in range(0, count, PAGE):
        page = run(f"available-{offset}", dict(query, offset=offset))
        end = min(count, offset + PAGE)
        assert page["total"] == count and page["offset"] == offset and len(page["items"]) == end - offset, page
        assert page["platform_hidden"] == 0 and page["official_tools"] == 285
        assert page["truncated"] is (end < count), page
        if end < count:
            assert page["next_offset"] == end, page
        else:
            assert "next_offset" not in page, page
        assert page["callable"] == [row.split(" · ")[1] for row in page["items"]], page
        assert page["capabilities"].keys() == set(page["callable"]), page
        for name, cap in page["capabilities"].items():
            assert cap == complete[name], name
            shape = ("assembly-json" if name in managed.VIEWS else
                     "none" if name == SETTINGS else "pair" if name in PAIRS else
                     "directory" if name in DIRECTORIES else "file")
            assert cap["callable"] is True and cap["source"] == "rea-mcp" and cap["input"] == shape, cap
            assert cap["description"].strip(), name
            if name == engineering.DETAIL:
                assert cap["selectors"].keys() == engineering.SELECTORS.keys() and all(cap["selectors"].values())
        listed.extend(page["items"])
    assert len(listed) == count and {row.split(" · ")[1] for row in listed} == views(), listed
    chinese = run("chinese", dict(query, query="available:程序集"))
    assert "managed · compare_managed_members" in chinese["items"] and set(chinese["items"]) <= set(listed), chinese
    # Guidance is exposed by its own native MCP server, never as a project file view.
    for name in sorted(GUIDANCE_TOOLS):
        guide = run("native-" + name, dict(query, query=name))
        assert guide["total"] == 1 and not guide["callable"], guide
        cap = guide["capabilities"][name]
        assert cap["callable"] is False and cap["status"] == "native-mcp-only" and "input" not in cap, cap
        reject("native-" + name, {"view": name}, "INVALID_ARGUMENT")
    for label, name in (("skill", "inspect_wasm_artifact"), ("index", "inspect_keyed_archive")):
        channel = label if sys.platform == "win32" else "index"
        indexed = run(label + "-only", dict(query, query=name))
        cap = indexed["capabilities"][name]
        assert cap["channel"] == channel and cap["status"] == channel + "-only", cap
        assert cap["callable"] is False and "input" not in cap and not indexed["callable"], cap
        reject("not-preview-" + name, {"view": name, "path": arguments("inspect_managed_artifact")["path"]}, "INVALID_ARGUMENT")
    for key, name in (("unavailable", "inspect_wasm_artifact"), ("guide-unavailable", "search_guidance")):
        unavailable = run(key, dict(query, query="available:" + name))
        assert unavailable["total"] == 0 and not unavailable["items"], unavailable

    single = arguments("inspect_managed_artifact")
    pair = arguments("compare_managed_members")
    for i, args in enumerate((
            {"view": "inspect_artifact"}, {"view": "compare_artifacts", "path": single["path"]},
            dict(single, view="compare_managed_members"), dict(single, other=pair["other"]),
            dict(single, view="inspect_wasm_artifact"), dict(single, method="0x06000001"),
            dict(single, detail="complete"), dict(single, command="ignored"), dict(single, offset=-1),
            dict(single, view=SETTINGS), {"view": DESKTOP}, {"view": OCI})):
        reject(f"official-invalid-{i}", args, "INVALID_ARGUMENT")
    for i, args in enumerate((dict(single, path="../q/outside.bin"), dict(pair, other="../q/outside.bin"),
                              dict(pair, path="Service/secrets/a.dll"))):
        reject(f"official-outside-{i}", args, "OUT_OF_SCOPE")

    reject("official-wrong-format", dict(arguments("inspect_api_contract"), view="inspect_pe_imports"),
           "UNSUPPORTED_FORMAT")
    for name in ("project_android_application_graph", "project_apple_application_graph",
                 "project_harmony_application_graph"):
        reject(name + "-wrong-package", dict(arguments(name), path=single["path"]), "UNSUPPORTED_FORMAT")
    screenshot = arguments("compare_web_screenshots")
    reject("image-no-pair", {"view":screenshot["view"], "path":screenshot["path"]}, "INVALID_ARGUMENT")
    reject("image-outside", dict(screenshot, other="../q/outside.bin"), "OUT_OF_SCOPE")
    results = {}
    project = root / "p"
    ReaDelivery.exercise(root, run, reject)

    def flutter_call(label, args, *, wrong_format=False):
        # Neither a successful read nor a rejected package may leave its private copy.
        source = project / args["path"]
        before = source.stat()
        contents = source.read_bytes()
        entries = set(source.parent.iterdir())
        if wrong_format:
            result = reject(label, args, "UNSUPPORTED_FORMAT")
        else:
            result = run(label, args)
        after = source.stat()
        assert before.st_ino == after.st_ino and before.st_mtime_ns == after.st_mtime_ns
        assert source.read_bytes() == contents and set(source.parent.iterdir()) == entries
        assert not list((root / "profile").glob("rea-*")), label
        return result

    for name in engineering.FLUTTER:
        plain_apk = arguments("project_android_application_graph")["path"]
        flutter_call(name + "-plain-apk", dict(arguments(name), path=plain_apk), wrong_format=True)
    for view, (data, other, expected) in fixtures.items():
        args = arguments(view)
        reply = flutter_call(view, args) if view in engineering.FLUTTER else run(view, args)
        check_projection(reply, args, data, other, expected)
        assert not reply["cache_hit"], reply
        if view == SETTINGS:
            check_projection(run(view + "-repeat", args), args, data, other, expected)
        elif view in DIRECTORIES:
            exercise_directory(project, run, reject, args, reply["items"])
        else:
            assert (project / args["path"]).read_bytes() == data, view
        if other is not None:
            assert (project / args["other"]).read_bytes() == other, view
        results[view] = reply["items"]

    original = results[single["view"]]
    repeat = run("repeat", single)
    assert repeat["cache_hit"] and repeat["items"] == original, repeat
    first = run("first", dict(single, limit=1))
    assert first["items"] == original[:1] and first["truncated"] and first["next_offset"] == 1, first
    second = run("next", dict(single, limit=1, offset=1))
    assert second["offset"] == 1 and second["items"] == original[1:2], second
    filtered = run("filtered", dict(single, query="nUmBeRs"))
    assert filtered["items"] == [line for line in original if "numbers" in line.lower()], filtered

    # Simulate external edits to a single input and to the second file of a
    # comparison. Repeated paths and byte lengths must not reuse stale results.
    for args, field, old, new, label in (
            (single, "path", b"Numbers", b"Letters", "changed"),
            (pair, "other", b"New", b"Alt", "pair-changed")):
        data, other, expected = fixtures[args["view"]]
        if field == "other":
            cached = run("pair-repeat", args)
            assert cached["cache_hit"] and cached["items"] == results[args["view"]], cached
        path = project / args[field]
        before = path.read_bytes()
        changed = before.replace(old, new)
        assert changed != before and len(changed) == len(before), (args, field)
        try:
            path.write_bytes(changed)
            fresh = run(label, args)
            assert not fresh["cache_hit"], fresh
            if field == "other":
                check_projection(fresh, args, data, changed, expected)
            else:
                check_projection(fresh, args, changed, None, "Letters")
            path.unlink()
            reject("official-missing-" + field, args, "UNREADABLE")
        finally:
            path.write_bytes(before)
    # Keep the two negative fixtures outside the successful sample trees.
    # Hard links must not be copied even when their local name looks harmless.
    nested = project / "Service/deep"
    nested.joinpath(*(["d"] * 17)).mkdir(parents=True)
    reject("official-too-deep", {"view": DESKTOP, "path": "Service/deep"}, "DIRECTORY_LIMIT")
    linked = project / "Service/linked"
    linked.mkdir()
    (linked / "Demo.dll").hardlink_to(root / "q/outside.bin")
    reject("official-hardlink", {"view": DESKTOP, "path": "Service/linked"}, "OUT_OF_SCOPE")
    assert (root / "q/outside.bin").read_bytes() == b"OtherProjectSample"


def verify(completed):
    expected = {"rea-official-" + key for key in cases().keys() | EXTRA}
    expected.update(f"rea-official-available-{offset}" for offset in range(0, len(views()), PAGE))
    assert completed.keys() == expected, expected.symmetric_difference(completed)
    for view, (data, other, marker) in cases().items():
        key = "rea-official-" + view
        sent, reply = completed[key]
        assert sent == arguments(view), sent
        check_projection(reply, sent, data, other, marker)
        if view == SETTINGS or view in DIRECTORIES:
            repeated = completed[key + "-repeat"][1]
            check_projection(repeated, arguments(view), data, other, marker)
        if view in DIRECTORIES:
            changed = completed[key + "-changed"][1]
            check_projection(changed, arguments(view), data, other, marker)
            assert repeated["items"][0] == reply["items"][0] != changed["items"][0], view
