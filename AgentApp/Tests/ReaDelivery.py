"""Exercise the real REA SDK with an inert file larger than the Agent response budget."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess


def large_sample():
    from ReaInspection import sample
    # Only data exports. No code, entry point or executable section.
    size, count = 0x20000, 2048
    data = bytearray(sample()[:512]) + bytearray(size)
    struct.pack_into("<I", data, 0xd0, size + 4096)
    struct.pack_into("<IIII", data, 0x108, 0x1000, 0x10000, 0, 0)
    struct.pack_into("<8sIIII12xI", data, 0x188, b".rdata", size, 0x1000, size, 512, 0x40000040)
    struct.pack_into("<12xIIIIIII", data, 0x200, 0x1040, 1, count, count, 0x1100, 0x3100, 0x5100)
    data[0x240:0x24b] = b"example.dll"
    for i in range(count):
        struct.pack_into("<I", data, 0x300 + 4 * i, 0x12000 + i)
        struct.pack_into("<I", data, 0x2300 + 4 * i, 0x6100 + 16 * i)
        struct.pack_into("<H", data, 0x4300 + 2 * i, i)
        struct.pack_into("16s", data, 0x5300 + 16 * i, f"Item{i:04d}".encode())
    return bytes(data)


def check(runtime, root):
    node = runtime / ("node.exe" if os.name == "nt" else "node")
    package = runtime / "node_modules/rea-agents"
    sdk = Path(__file__).resolve().parents[1] / "Tools/Skills/dotnet-engineering/scripts/rea_mcp.mjs"
    data = large_sample()
    target = root / "delivery.bin"
    target.write_bytes(data)
    # Observe the live budget response and native pages. Replay *only* altered
    # material to the validator, with no second producer or external transport.
    script = sdk.read_text("utf-8") + r"""
import assert from 'node:assert/strict';
const recover = completeDelivery;
const deliver = deliveryResult;
let verified = false, verifiedWithheld = false;
deliveryResult = async (load, call, operation, reply, retainedId) => {
    if (operation === 'inspect_managed_members') {
        assert.equal(reply.isError, true);
        const details = JSON.parse(reply.content[0].text).error.details;
        assert.equal(details.resource, 'transport');
        assert.equal(details.operation, operation);
        assert.equal(details.reported_limits.agent_budget.retained, 'session');
        const actual = await deliver(load, call, operation, reply, retainedId);
        assert(actual.retainedPages >= 1 && actual.structuredContent.operation === operation);
        const bad = structuredClone(reply);
        const content = JSON.parse(bad.content[0].text);
        delete content.error.details.reported_limits.agent_budget.next;
        bad.content[0].text = JSON.stringify(content);
        assert.equal((await deliver(load, call, operation, bad)).retainedError, 'limit');
        content.error.details.operation = 'inspect_artifact';
        bad.content[0].text = JSON.stringify(content);
        assert.equal(await deliver(load, call, operation, bad), bad);
        verifiedWithheld = true;
        return actual;
    }
    return deliver(load, call, operation, reply, retainedId);
};
completeDelivery = async (load, call, operation, envelope, id, withheld) => {
    if (withheld) return recover(load, call, operation, envelope, id, withheld);
    const { delivery } = envelope;
    assert.equal(delivery.retained, 'session');
    assert(delivery.complete_bytes > delivery.budget_bytes);
    const pages = [];
    const actual = await recover(load, async (tool, params) => {
        assert.equal(tool, 'inspect_analysis_view');
        assert.equal(params.retain_page, false);
        assert.equal(params.source.evidence_id, delivery.evidence_id);
        assert.equal(params.view.kind, 'evidence-json');
        const answer = await call(tool, params);
        pages.push(answer);
        return answer;
    }, operation, envelope);
    assert(pages.length >= 2);
    assert.equal(actual.retainedPages, pages.length);
    for (const change of [
        e => e.delivery.next.arguments.source.kind = 'evidence-file',
        e => e.delivery.complete_bytes++,
        e => e.delivery.evidence_id = e.summary.evidence_id,
        e => e.summary.normalized_result.parent_operation = 'inspect_artifact',
        (_, p) => p.reverse(),
        (_, p) => p.pop(),
        (_, p) => p[0].structuredContent.normalized_result.coverage.exhausted = true,
        (_, p) => p[0].structuredContent.normalized_result.text += 'x'
    ]) {
        const bad = structuredClone(envelope), replies = structuredClone(pages);
        change(bad, replies);
        await assert.rejects(recover(load, async () => replies.shift(), operation, bad));
    }
    const restored = await recover(load, call, operation, undefined, delivery.evidence_id);
    assert.deepEqual(restored, actual);
    verified = true;
    return actual;
};
await reaSession(process.argv[1], ['inspect_native_exports', 'inspect_analysis_view', 'inspect_managed_members', 'inspect_managed_artifact',
    'inspect_pe_imports', 'inspect_pe_resources'], 25000);
assert(process.env.REA_AGENT_RESULT_BUDGET_BYTES ? verifiedWithheld : verified);
"""
    from ReaManagedChecks import api_sample
    from ReaInspection import sample
    from ReaFormatChecks import resource_sample
    managed = root / "inert.dll"
    managed.write_bytes(api_sample())
    env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
    # Isolate the low-budget refusal from normal delivery. The length
    # of the directory name must not decide which branch gets exercised.
    for withheld in (False, True):
        if withheld:
            env["REA_AGENT_RESULT_BUDGET_BYTES"] = "4096"
        with subprocess.Popen([node, "--permission", f"--allow-fs-read={package}", f"--allow-fs-read={target}",
                               f"--allow-fs-read={managed}",
                               "--no-addons", "--no-global-search-paths", "--disallow-code-generation-from-strings",
                               "--max-old-space-size=192", "--input-type=module", "--eval", script, package],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, cwd=root) as process:
            try:
                assert json.loads(process.stdout.readline()) == {"ready": True}
                if withheld:
                    request = dict(name="inspect_managed_members", arguments=dict(path=str(managed)))
                    process.stdin.write(json.dumps(request).encode() + b"\n")
                    process.stdin.flush()
                    reply = json.loads(process.stdout.readline())
                    assert reply["structuredContent"]["subject"]["identity"]["sha256"] == hashlib.sha256(api_sample()).hexdigest()
                else:
                    message = dict(name="inspect_native_exports", arguments=dict(path=str(target)))
                    process.stdin.write(json.dumps(message).encode() + b"\n")
                    process.stdin.flush()
                    answer = json.loads(process.stdout.readline())
                    assert answer["retainedPages"] >= 2
                    record = answer["structuredContent"]
                    assert record["operation"] == message["name"]
                    assert record["subject"]["identity"]["sha256"] == hashlib.sha256(data).hexdigest()
                    assert [e["name"] for e in record["normalized_result"]["exports"]] == [f"Item{i:04d}" for i in range(2048)]

                    def evidence(name, **args):
                        process.stdin.write(json.dumps(dict(name=name, arguments=args)).encode() + b"\n")
                        process.stdin.flush()
                        return json.loads(process.stdout.readline())["structuredContent"]["normalized_result"]

                    parent = evidence("inspect_managed_artifact", path=str(managed), detail="summary")
                    assert parent["artifact"]["sha256"] == hashlib.sha256(api_sample()).hexdigest()
                    assembly = parent["summary"]["assembly"]
                    assert (assembly["name"], assembly["version"]) == ("Numbers", "1.0.0.0")
                    for collection, title in (("references", "System"), ("resources", "Demo.Images")):
                        source = dict(kind="retained-evidence", evidence_id=parent["parent_evidence_id"])
                        page = evidence("inspect_analysis_view", source=source,
                                        view=dict(kind="managed", collection=collection, offset=0, limit=1))
                        assert page["parent_evidence_id"] == source["evidence_id"]
                        row, = page["item"]
                        assert row["name"] == title and page["coverage"]["exhausted"]
                        if collection == "references":
                            assert row["version"] == "4.0.0.0" and row["culture"] is None
                        else:
                            assert row["visibility"] == "public" and row["embedded"]

                    def inspect(name, payload, *, invalid=False):
                        target.write_bytes(payload)
                        process.stdin.write(json.dumps(dict(name=name, arguments=dict(path=str(target)))).encode() + b"\n")
                        process.stdin.flush()
                        body = json.loads(process.stdout.readline())
                        if invalid:
                            assert body["isError"] and json.loads(body["content"][0]["text"])["error"]["code"] == "unsupported_target"
                            return
                        evidence = body["structuredContent"]
                        assert evidence["operation"] == name
                        assert evidence["subject"]["identity"]["sha256"] == hashlib.sha256(payload).hexdigest()
                        return evidence["normalized_result"]

                    table = inspect("inspect_pe_imports", sample())["imports"]
                    assert [(dll["name"], sym["name"]) for dll in table for sym in dll["functions"]] == [
                        ("fixture.dll", "ExampleImport")]
                    assert inspect("inspect_native_exports", sample())["exports"][0]["name"] == "ExampleExport"
                    item, = inspect("inspect_pe_resources", resource_sample())["resources"]
                    assert [item[k]["id"] for k in ("type", "name", "language")] == [10, 42, 1033]
                    assert item["payload"]["location"]["bytes"] == 8
                    inspect("inspect_pe_imports", b"plain text", invalid=True)
                    inspect("inspect_pe_resources", b"plain text", invalid=True)
                    inspect("inspect_pe_resources", resource_sample()[:-1], invalid=True)
                process.stdin.close()
                assert process.wait(timeout=10) == 0
            finally:
                if process.poll() is None:
                    process.kill()
    assert target.read_bytes() == resource_sample()[:-1]


def partial_elf():
    # Metadata only. The middle DT_NEEDED refers past the end of the string table.
    names = b"\0libAlpha.so\0libOmega.so\0"
    records = [(5, 320), (10, len(names)), (1, 1), (1, len(names)), (1, 13), (0, 0)]
    data = bytearray(320 + len(names))
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\x02\x01\x01", 3, 62, 1, 0,
                     64, 0, 0, 64, 56, 2, 0, 0, 0)
    struct.pack_into("<IIQQQQQQ", data, 64, 1, 4, 0, 0, 0, len(data), len(data), 4096)
    struct.pack_into("<IIQQQQQQ", data, 120, 2, 4, 192, 192, 192, 96, 96, 8)
    for i, pair in enumerate(records):
        struct.pack_into("<QQ", data, 192 + i * 16, *pair)
    data[320:] = names
    return bytes(data)


def elf_pages(target, run):
    target.write_bytes(partial_elf())
    args = dict(path="Service/Large.bin", view="inspect_elf_dependencies", limit=1)
    detail = dict(args, view="inspect_analysis_view", query="needed")
    for label, request, offset, expected, more, filtered in (
            ("raw", dict(args, limit=3), 3, ["needed=libAlpha.so", "needed=?", "needed=libOmega.so"], False, False),
            ("middle", args, 4, ["needed=?"], True, False),
            ("after", args, 5, ["needed=libOmega.so"], False, False),
            ("match", dict(args, query="lib"), 0, ["needed=libAlpha.so"], True, True),
            ("match-tail", dict(args, query="lib"), 1, ["needed=libOmega.so"], False, True),
            ("detail", detail, 1, ["name=?"], True, False),
            ("exact", dict(detail, query="needed:libOmega.so"), 0, ["name=libOmega.so"], False, True)):
        page = run("elf-" + label, dict(request, offset=offset))
        assert page["items"] == expected and page["truncated"], page
        assert page["source_coverage"]["status"] == "partial" and page["source_coverage"]["filtered"] is filtered
        assert ("next_offset" in page) is more and (not more or page["next_offset"] == offset + 1), page
        if label != "raw":
            assert page["evidence_reused"], page


def exercise(root, run, reject):
    from ReaFormatChecks import resource_sample
    from ReaInspection import sample
    target = root / "p/Service/Large.bin"
    target.write_bytes(large_sample())
    args = dict(path="Service/Large.bin", view="inspect_native_exports", query="Item", limit=2)
    first = run("budget-full", args)
    assert first["items"] == ["导出 Item0000", "导出 Item0001"] and first["next_offset"] == 2, first
    assert first["provider"] == "rea-mcp" and not first["cache_hit"] and not first["evidence_reused"]
    tail = run("budget-tail", dict(args, offset=2046))
    assert tail["evidence_reused"] and not tail["cache_hit"] and not tail["truncated"], tail
    assert tail["items"] == ["导出 Item2046", "导出 Item2047"] and "next_offset" not in tail, tail
    selection = dict(args, view="inspect_analysis_view", query="exports", offset=33)
    detail = run("budget-selection", selection)
    assert detail["evidence_reused"] and detail["total"] == 2048 and "Item0033" in detail["items"][0], detail
    exact = run("exact-export", dict(selection, offset=0, query="exports:Item0033"))
    assert exact["evidence_reused"] and exact["total"] == 1 and exact["items"] == detail["items"][:1], exact
    empty = run("exact-absent", dict(selection, offset=0, query="exports:Item"))
    assert empty["total"] == 0 and not empty["items"] and empty["source_coverage"]["filtered"]
    assert not detail["source_coverage"]["filtered"] and first["source_coverage"]["filtered"]
    assert all("ev_" not in str(page) and "normalized_result" not in str(page) for page in (first, tail, detail))
    for key in ("source", "retainedId", "delivery"):
        reject("invalid-" + key, dict(args, **{key: "not-a-source"}), "INVALID_ARGUMENT")
    # A change at the same path invalidates both the page and the source.
    data = bytearray(large_sample())
    data[0x5300:0x5308] = b"Demo0000"
    target.write_bytes(data)
    selected = run("budget-changed", dict(selection, offset=0))
    assert not selected["cache_hit"] and not selected["evidence_reused"] and "Demo0000" in selected["items"][0]
    direct = run("budget-restore", dict(args, query="Demo"))
    assert direct["evidence_reused"] and direct["items"] == ["导出 Demo0000"], direct

    data = bytearray(sample())
    struct.pack_into("32s", data, 0x250, b"?Calculate@Demo@@")
    struct.pack_into("32s", data, 0x2e2, b"?Calculate@Client@@")
    target.write_bytes(data)
    symbol = run("named-export", dict(args, query="calculate@demo"))
    assert symbol["items"] == ["导出 ?Calculate@Demo@@"], symbol
    imported = run("named-import", dict(args, view="inspect_pe_imports", query="@client"))
    assert imported["items"] == ["fixture.dll!?Calculate@Client@@"], imported
    data = bytearray(resource_sample())
    struct.pack_into("<HHI", data, 512 + 24 + 12, 1, 0, 0x80000070)
    struct.pack_into("<H", data, 512 + 0x70, 4)
    data[512 + 0x72:512 + 0x7a] = "文件资源".encode("utf-16-le")
    target.write_bytes(data)
    resource = dict(args, view="inspect_pe_resources", query="文件资源")
    names = run("named-resource", resource)
    assert names["items"] == ["类型 #10 · 名称 文件资源 · 语言 #1033 · 8 字节"], names
    assert "DATAONLY" not in str(names) and "utf16le_hex" not in str(names)
    data[512 + 0x72:512 + 0x7a] = ".env".encode("utf-16-le")
    target.write_bytes(data)
    private = run("hidden-resource", dict(resource, query="", limit=8))
    assert "[已省略]" in str(private) and ".env" not in str(private), private
    for i, payload in enumerate((b"plain text", resource_sample()[:-1])):
        target.write_bytes(payload)
        reject("wrong-resource-" + str(i), resource, "UNSUPPORTED_FORMAT")
    elf_pages(target, run)


CASES = {"budget-full", "budget-tail", "budget-selection", "budget-changed", "budget-restore", "exact-export", "exact-absent",
         "named-export", "named-import", "named-resource", "hidden-resource"}
CASES.update("elf-" + suffix for suffix in ("raw", "middle", "after", "match", "match-tail", "detail", "exact"))
