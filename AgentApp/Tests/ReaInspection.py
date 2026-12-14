"""Read-only REA checks for the desktop's project MCP, using only inert fixture bytes."""
import hashlib
import json
import os
from pathlib import Path
import struct

from TicketSandboxFixture import filesystem_path


SAMPLE = "Service/sample data.bin"
ROWS_FILE = "Service/rows.txt"
ROWS = [f"Sample line {i:03d}" for i in range(65)]
LIMIT_CASES = ((None, 20), (1, 1), (64, 64), (65, 64), (100, 64), (2**33, 64))
MARKER = "ReaFixture"
TAIL = "the amber kite"
LONG_LINE = "We walked beside the river. " * 11 + "Then we saw " + TAIL + " above the trees."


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


def configure_runtime(root, env, real, agent=None):
    if not real:
        env["AGENTAPP_REA_ROOT"] = str(root / "missing-rea")
        return
    configured = env.get("AGENTAPP_REA_ROOT")
    runtime = Path(configured or Path(__file__).resolve().parents[2] / "runtime/rea")
    node = runtime / ("node.exe" if os.name == "nt" else "node")
    if not node.is_file() or not (runtime / "node_modules/rea-agents/scripts/rea.mjs").is_file():
        if configured:
            raise AssertionError("Configured AGENTAPP_REA_ROOT lacks Node or the REA package")
        print("Optional local REA runtime is not installed")
        raise SystemExit(77)
    if not configured and agent and runtime.parent.parent in agent.resolve().parents:
        env.pop("AGENTAPP_REA_ROOT", None)
        print("Testing AgentApp runtime/rea discovery without AGENTAPP_REA_ROOT", flush=True)
    else:
        env["AGENTAPP_REA_ROOT"] = str(runtime.resolve())


def prepare(root, env, agent):
    dispatch = env.get("AGENT_PROTOCOL_CASE") == "rea-dispatch"
    configure_runtime(root, env, dispatch or env["AGENT_DIRECT_WORKFLOW"] == "rea-runtime", agent)
    (root / "p" / SAMPLE).write_bytes(sample())
    if dispatch:
        return
    (root / "p" / ROWS_FILE).write_bytes("\n".join(ROWS).encode("ascii"))
    (root / "q" / SAMPLE.split("/")[-1]).write_bytes(b"OtherProjectSample")
    with (root / "p/large.bin").open("wb") as large:
        large.truncate(32 * 1024 * 1024 + 1)


def exercise(root, thread, turn, tools, tool_result):
    spec, = [row for row in tools if row["name"] == "rea_inspect"]
    assert spec["annotations"]["readOnlyHint"] is True, spec
    schema = spec["inputSchema"]
    fields = schema["properties"]
    assert schema["required"] == ["path"] and schema["additionalProperties"] is False, schema
    assert set(fields) == {"path", "view", "query", "limit", "public_note"}, fields
    assert set(fields["view"]["enum"]) == {"overview", "strings", "imports", "exports"}
    assert fields["view"]["default"] == "overview" and fields["query"]["maxLength"] == 128
    limit = fields["limit"]
    assert (limit["type"], limit["minimum"], limit["default"]) == ("integer", 1, 20), limit
    assert "maximum" not in limit and "64" in limit["description"], limit
    assert not any(row["name"].startswith("rea_") and row != spec for row in tools)

    def inspect(label, args, failed=False):
        return tool_result(thread, turn, "rea-" + label, "rea_inspect", args, expect_error=failed)

    outside = root / "q/sample data.bin"
    def reject(label, args, code):
        error = json.loads(inspect(label, args, True))
        assert error["ok"] is False and error["code"] == code and error["message"], error
        assert "OtherProjectSample" not in str(error)

    if os.getenv("AGENT_PROTOCOL_CASE") == "rea-dispatch":
        result = inspect("assigned", {"path":SAMPLE,"view":"exports"})
        assert result["ok"] is True and result["items"] == ["ExampleExport"] and result["engine"] == "REA", result
        assert result["path"] == SAMPLE and result["view"] == "exports" and "rea-agents 7.1.0" in result["summary"]
        assert (root / "p" / SAMPLE).read_bytes() == sample()
        return

    reject("parent", {"path":"../q/sample data.bin"}, "OUT_OF_SCOPE")
    reject("absolute", {"path":outside.as_posix()}, "OUT_OF_SCOPE")
    reject("directory", {"path":"Service"}, "UNREADABLE")
    reject("large", {"path":"large.bin"}, "SIZE_LIMIT")
    reject("missing-path", {}, "INVALID_ARGUMENT")
    for i, fields in enumerate(({"view":"unknown"}, {"query":123}, {"query":"a"*129}, {"unexpected":True})):
        reject("invalid-" + str(i), dict(path=SAMPLE, **fields), "INVALID_ARGUMENT")
    for i, value in enumerate((0, -1, True, "50", 1.5, None)):
        reject(f"bad-limit-{i}", {"path":SAMPLE, "limit":value}, "INVALID_ARGUMENT")
    if os.environ["AGENT_DIRECT_WORKFLOW"] == "rea-runtime":
        # One more row than the cap distinguishes a genuinely bounded page from a short file.
        for requested, effective in LIMIT_CASES:
            args = {"path":ROWS_FILE, "view":"strings"}
            if requested is not None:
                args["limit"] = requested
            result = inspect(f"page-{requested}", args)
            assert result["ok"] is True and result["effective_limit"] == effective, result
            assert result["items"] == ROWS[:effective] and result["truncated"] is True, result
        for view, token in (("overview", hashlib.sha256(sample()).hexdigest()), ("strings", MARKER),
                            ("imports","ExampleImport"), ("exports","ExampleExport")):
            args = {"path":SAMPLE, "public_note":"Inspect the local fixture"}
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
    else:
        reject("missing", {"path":SAMPLE}, "REA_UNAVAILABLE")
    assert outside.read_bytes() == b"OtherProjectSample" and (root / "p" / SAMPLE).read_bytes() == sample()


def verify(profile, main, work, turns):
    assert work["completed"] and work["workflow"]["mode"] == "explore" and not work["workflow"].get("build"), work
    turn, = turns
    assert not turn["automatic"] and turn["binding"] == {"number":work["number"], "id":work["id"]}
    receipts = [r for path in filesystem_path(profile / "project-tool-runs").glob("*/*.json")
                if (r := json.loads(path.read_bytes()))["name"] == "rea_inspect"]
    assert receipts and all(r["session"] == main["id"] and r["thread"] == main["threadId"] and
                            r["ticketNumber"] == work["number"] for r in receipts)
    successful = {r["id"] for r in receipts if r["status"] == "completed"}
    expected = set()
    if os.environ["AGENT_DIRECT_WORKFLOW"] == "rea-runtime":
        expected = {"rea-overview", "rea-strings", "rea-imports", "rea-exports", "rea-tail"}
        expected.update(f"rea-page-{requested}" for requested, _ in LIMIT_CASES)
    assert successful == expected, successful
    print("Verified REA project scope, read-only workflow and MCP receipts", sorted(successful))
