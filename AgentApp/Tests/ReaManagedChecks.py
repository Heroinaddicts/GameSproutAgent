"""In-memory ECMA-335 declarations for the REA managed views. No entry point or method bodies."""
import struct

from ReaInspection import sample


def api_sample(*, updated=False, oversized=False, alias_count=0, interop=False, parameters=1):
    strings, blobs = bytearray(b"\0"), bytearray(b"\0")

    def name(value):
        index = len(strings)
        strings.extend(value.encode("ascii") + b"\0")
        return index

    def blob(value):
        index = len(blobs)
        blobs.extend(bytes([len(value)]) + value)
        return index

    def method(label, signature, access=6):
        return struct.pack("<I5H", 0, 0x1003, 0x90 | access, name(label), blob(signature), 1)

    # Reorder TypeRef and MethodDef rows between builds. The Keep overload
    # still refers to the same type, whereas one Step overload changes.
    refs = [struct.pack("<3H", 6, name(t), name("System")) for t in ("Object", "Uri")]
    step = method("Step", bytes([0, parameters, 8]) + (b"\x02" if updated else b"\x08") * parameters)
    text = method("Step", b"\x00\x01\x08\x0e")
    rows = {
        0: [struct.pack("<5H", 0, name("Numbers.dll"), 1, 0, 0)],
        1: refs[::-1] if updated else refs,
        2: [struct.pack("<I5H", 0, name("<Module>"), 0, 0, 1, 1),
            struct.pack("<I5H", 1, name("Box"), name("Demo"), 9 if updated else 5, 1, 1),
            struct.pack("<I5H", 2, name("New" if updated else "Old"), 0, 0, 2, 5),
            struct.pack("<I5H", 0, name("Internal"), name("Demo"), 0, 2, 6),
            struct.pack("<I5H", 2, name("Nested"), 0, 0, 2, 6)],
        4: [struct.pack("<3H", 0x8056, name("Title"), blob(b"\x06\x0e"))],
        6: [text if updated else step, step if updated else text,
            method("Keep", b"\x00\x01\x01\x12" + (b"\x05" if updated else b"\x09")),
            method("PrivateB" if updated else "PrivateA", b"\x00\x00\x01", 1),
            method("Tick", b"\x00\x00\x01"),
            method("HiddenB" if updated else "HiddenA", b"\x00\x00\x01")],
        11: [struct.pack("<3H", 0x0e, 4, blob("OmittedConstant".encode("utf-16le")))],
        32: [struct.pack("<I4HI3H", 0x8004, 1, int(updated), 0, 0, 0, 0, name("Numbers"), 0)],
        35: [struct.pack("<4HI4H", 4, 0, 0, 0, 0, 0, name("System"), 0, 0)],
        40: [struct.pack("<IIHH", 0, 1, name("Demo.Images"), 0)],
        41: [struct.pack("<HH", 3, 2), struct.pack("<HH", 5, 4)],
    }
    if interop:
        # A single ECMA-335 ImplMap declaration. There is no executable method body.
        rows[6][0] = struct.pack("<I5H", 0, 0x80, 0x2096, name("OmittedSum"), blob(b"\0\0\x08"), 1)
        rows[26] = [struct.pack("<H", name("OmittedNative.dylib"))]
        rows[28] = [struct.pack("<4H", 0x201, 3, name("OmittedSum"), 1)]
        rows = dict(sorted(rows.items()))
    if alias_count:
        # Two extern aliases can name different System.Uri types. REA's
        # nominal signature intentionally omits which assembly supplies them.
        rows[35].append(struct.pack("<4HI4H", 1, 0, 0, 0, 0, 0, name("Demo"), 0, 0))
        rows[1].append(struct.pack("<3H", 10, name("Uri"), name("System")))
        rows[6][:2] = [method("Step", b"\x00\x01\x08\x12\x09"),
                       method("Step", b"\x00\x01\x08\x12\x0d", 6 if alias_count == 2 else 1)]
    if oversized:
        # TypeDefOrRef widens to 4 bytes. The admitted table extent fits the
        # input, but REA must refuse the expanded TypeDef list before allocation.
        rows = {0: rows[0], 2: [struct.pack("<IHHIHH", 0, name("Bulk"), 0, 0, 1, 1)] * 105000, 32: rows[32]}
    tables = struct.pack("<IBBBBQQ", 0, 2, 0, 0, 1, sum(1 << i for i in rows), 0)
    tables += b"".join(struct.pack("<I", len(table)) for table in rows.values())
    tables += b"".join(row for table in rows.values() for row in table)
    user = "OmittedLiteral".encode("utf-16le") + b"\0"
    streams = {b"#~": tables, b"#Strings": strings, b"#GUID": bytes(range(16)),
               b"#Blob": blobs, b"#US": bytes([0, len(user)]) + user}
    header = struct.pack("<4sHHII12sHH", b"BSJB", 1, 1, 0, 12, b"v4.0.30319", 0, len(streams))
    start = len(header) + sum(8 + (len(key) + 4) // 4 * 4 for key in streams)
    body = bytearray()
    for key, value in streams.items():
        header += struct.pack("<II", start + len(body), len(value)) + key + bytes(4 - len(key) % 4)
        body.extend(value)
        body.extend(bytes(-len(value) % 4))
    metadata = header + body
    resource = b"OmittedResource"
    payload = struct.pack("<I", len(resource)) + resource
    size = (128 + len(metadata) + len(payload) + 511) // 512 * 512
    data = bytearray(sample()[:512]) + bytearray(size)
    data[0x108:0x188] = bytes(128)
    struct.pack_into("<I", data, 0xd0, 4096 + (size + 4095) // 4096 * 4096)
    struct.pack_into("<II", data, 0x108 + 14 * 8, 0x1000, 72)
    struct.pack_into("<III", data, 0x190, size, 0x1000, size)
    struct.pack_into("<IHH6I", data, 0x200, 72, 2, 5, 0x1080, len(metadata), 1, 0,
                     0x1080 + len(metadata), len(payload))
    data[0x280:0x280 + len(metadata) + len(payload)] = metadata + payload
    return bytes(data)


def check_rea_managed(inspect):
    before, after = api_sample(), api_sample(updated=True)

    def page(view, left=before, **options):
        result = inspect(left, view, **options)
        assert result.get("ok") is True and 0 < len(result["summary"]) <= 512, result
        assert "Omitted" not in str(result), result
        return result

    # Assembly and its reference/resource declarations use the retained MCP
    # source exercised by ReaDelivery.check and the desktop ReaInspection suite.
    for view, term in (("types", "public Demo.Box"), ("fields", "public const Demo.Box::Title : string")):
        result = page(view)
        assert any(term in line for line in result["items"]), result
    unchanged = page("compare", other=before)
    assert unchanged["items"] == unchanged["directions"] == [], unchanged
    delta = page("compare", other=after)
    lines = delta["items"]
    directions = ["removed"] * 3 + ["added"] * 3
    assert not delta["truncated"] and delta["directions"] == directions, delta
    assert lines == [
        "type Demo.Box/Old", "method Demo.Box::Step(i4) -> i4 · default",
        "method Demo.Box/Old::Tick() -> void · default",
        "type Demo.Box/New", "method Demo.Box::Step(bool) -> i4 · default",
        "method Demo.Box/New::Tick() -> void · default",
    ], delta
    reverse = page("compare", left=after, other=before)
    assert reverse["items"] == lines[3:] + lines[:3] and reverse["directions"] == directions, reverse
    first = page("compare", other=after, query="sTeP", limit=1)
    assert first.get("next_offset") == 1 and first["truncated"] and first["items"] == [lines[1]], first
    assert first["directions"] == ["removed"], first
    last = page("compare", other=after, query="sTeP", limit=1, offset=1)
    assert "next_offset" not in last and not last["truncated"] and last["items"] == [lines[4]], last
    assert last["directions"] == ["added"], last
    one, both = api_sample(alias_count=1), api_sample(alias_count=2)
    unchanged = page("compare", left=both, other=both)
    assert unchanged["items"] == unchanged["directions"] == [], unchanged
    for left, right, direction in ((one, both, "added"), (both, one, "removed")):
        diff = page("compare", left=left, other=right)
        change, = diff["items"]
        assert diff["directions"] == [direction], diff
        assert change.startswith("method Demo.Box::Step(") and "System.Uri" in change, change
    for data, view, other, code in (
            (sample(), "types", None, "UNSUPPORTED_FORMAT"),
            (before, "compare", b"plain text", "UNSUPPORTED_FORMAT"),
            (before, "compare", after.replace(b"BSJB", b"    "), "PARSE_FAILED"),
            (before, "compare", api_sample(oversized=True), "PARSE_LIMIT")):
        result = inspect(data, view, other=other)
        assert result.get("ok") is False and result["code"] == code, result
    print("Managed declarations, public overloads, nested visibility, paging and budgets OK")
