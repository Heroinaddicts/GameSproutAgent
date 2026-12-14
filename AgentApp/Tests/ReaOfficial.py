"""End-to-end checks for the fixed official operations behind rea_inspect."""
from functools import lru_cache
import hashlib
import json
import re


PAIRS = {"compare_artifacts", "compare_managed_members"}
SETTINGS = "inspect_analysis_settings"
DESKTOP = "inspect_desktop_application"
OCI = "inspect_oci_image_layout"
DIRECTORIES = (DESKTOP, OCI)
EXTRA = {"index", "available", "available-tail", "chinese", "unavailable", "repeat", "first", "next",
         "filtered", "changed", "pair-repeat", "pair-changed", SETTINGS + "-repeat"}
EXTRA.update(view + suffix for view in DIRECTORIES for suffix in ("-repeat", "-changed"))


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
                   ReaFormatOfficial, ReaDeclarationOfficial, ReaCacheOfficial):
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
    args["path"] = f"Service/{view}" if view in DIRECTORIES else f"Service/{view}.bin"
    if view in PAIRS:
        args["other"] = f"Service/{view}-other.bin"
    return args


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
    if view == "recover_protobuf_descriptors":
        assert any("顶层消息 1" in line for line in rows), rows
    if view == SETTINGS:
        assert "path" not in reply and reply["cache_hit"] is False, reply
        assert not re.search(r"SHA|[0-9a-f]{64}", str(reply), re.IGNORECASE), reply
    else:
        assert reply["path"] == args["path"], reply
        if view in DIRECTORIES:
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


def exercise(root, inspect, reject):
    def run(label, args):
        return inspect("official-" + label, args)

    fixtures = cases()
    count = len(fixtures)
    index = run("index", {"view": "inventory"})
    assert index["total"] == index["official_tools"] == 285 and index["official_groups"] == 19, index
    assert index["available_views"] == 19 and index["callable_tools"] == count, index
    assert "cache_hit" not in index, index
    query = {"view": "inventory", "query": "available:", "limit": 16}
    first = run("available", query)
    assert first["total"] == count and first["truncated"] and first["next_offset"] == 16, first
    tail = run("available-tail", dict(query, offset=first["next_offset"], limit=64))
    assert not tail["truncated"] and "next_offset" not in tail, tail
    listed = first["items"] + tail["items"]
    assert len(listed) == count and {row.split(" · ")[1] for row in listed} == fixtures.keys(), listed
    for page in (first, tail):
        assert page["callable"] == [row.split(" · ")[1] for row in page["items"]], page
    chinese = run("chinese", dict(query, query="available:程序集"))
    assert "managed · compare_managed_members" in chinese["items"] and set(chinese["items"]) <= set(listed), chinese
    unavailable = run("unavailable", dict(query, query="available:inspect_wasm_artifact"))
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
    results = {}
    project = root / "p"
    for view, (data, other, expected) in fixtures.items():
        args = arguments(view)
        reply = run(view, args)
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


def verify(receipts):
    completed = {row["id"]: row for row in receipts if row["status"] == "completed"}
    expected = {"rea-official-" + key for key in cases().keys() | EXTRA}
    assert completed.keys() == expected, expected.symmetric_difference(completed)
    for view, (data, other, marker) in cases().items():
        row = completed["rea-official-" + view]
        assert row["args"]["view"] == view, row["id"]
        reply = json.loads(row["output"])
        check_projection(reply, arguments(view), data, other, marker)
        if view == SETTINGS or view in DIRECTORIES:
            repeated = json.loads(completed[row["id"] + "-repeat"]["output"])
            check_projection(repeated, arguments(view), data, other, marker)
        if view in DIRECTORIES:
            changed = json.loads(completed[row["id"] + "-changed"]["output"])
            check_projection(changed, arguments(view), data, other, marker)
            assert repeated["items"][0] == reply["items"][0] != changed["items"][0], view
    print(f"Verified all {len(cases())} official REA operations, inventory filters, cached pages and saved receipts")
