"""Exercise the real MCP body limit and resumable drafts. No model or shell is involved."""
import hashlib
import http.client
import json
import os
from pathlib import Path
from urllib.parse import urlsplit


def check_chunks(route, thread, turn):
    endpoint = urlsplit(route["url"])
    project = Path(os.environ["AGENT_PROTOCOL_DIR"]) / "p"
    path = "Service/chunks.txt"
    target = project / path

    def send(tag, name, args, *, size=None, fail=False):
        meta = {"threadId": thread, "callId": "chunks-" + tag, "x-codex-turn-metadata": {"turn_id": turn}}
        body = {"jsonrpc": "2.0", "id": tag, "method": "tools/call",
                "params": {"name": name, "arguments": args, "_meta": meta}}
        raw = json.dumps(body, ensure_ascii=False).encode()
        if size:
            assert len(raw) <= size
            raw = raw.ljust(size)
        conn = http.client.HTTPConnection(endpoint.hostname, endpoint.port, timeout=15)
        try:
            conn.request("POST", endpoint.path, raw, {**route["http_headers"], "Content-Type": "application/json"})
            resp = conn.getresponse()
            assert resp.status == 200, (tag, resp.status)
            reply = json.load(resp)["result"]
            text = reply["content"][0]["text"]
            assert reply["isError"] == fail, (tag, text[:200])
            return text if fail else json.loads(text)
        finally:
            conn.close()

    segment = '多行文本 🌱\r\n"quoted" \\ 路径\n' * 650
    args = {"path": path, "text": segment, "kind": "more"}
    overflow = send("over", "ticket_stage_text", args, size=65537, fail=True)
    assert "65536" in overflow and "ticket_stage_text" in overflow and not target.exists()
    first = send("start", "ticket_stage_text", args, size=65536)
    assert first["parts"] == 1 and first["bytes"] == len(segment.encode())
    draft = first["draft_id"]
    # An interrupted draft cannot be committed. Invalid attempts leave the old part usable.
    rejected = send("unfinished", "ticket_create_file", {"path": path, "draft_id": draft}, fail=True)
    assert "INCOMPLETE_DRAFT" in rejected and not target.exists()
    refused = send("different", "ticket_stage_text", dict(args, path="Service/other.txt", previous_id=draft), fail=True)
    assert "INVALID_DRAFT" in refused
    refused = send("limit", "ticket_stage_text", dict(args, text="汉"*10923, previous_id=draft), fail=True)
    assert "INVALID_CHUNK" in refused
    page = send("resume", "ticket_read_draft", {"path": path, "draft_id": draft})
    assert page["kind"] == "more" and segment.startswith(page["text"])
    unicode_part = send("unicode", "ticket_stage_text", dict(args, text="a"*4095 + "🌱\n"))
    recover = {"path": path, "draft_id": unicode_part["draft_id"]}
    head = send("page-one", "ticket_read_draft", recover)
    assert head["next_offset"] == 4095 and head["text"] == "a"*4095
    tail = send("page-two", "ticket_read_draft", dict(recover, offset=head["next_offset"]))
    assert tail["next_offset"] == -1 and tail["text"] == "🌱\n"
    send("bad-offset", "ticket_read_draft", dict(recover, offset=4096), fail=True)
    for i in range(2, 5):
        response = send(str(i), "ticket_stage_text", dict(args, previous_id=draft, text=segment+("final-tag" if i==4 else ""),
                                                          kind="file" if i == 4 else "more"))
        assert response["parts"] == i and not target.exists()
        draft = response["draft_id"]
    expected = (segment * 4 + "final-tag").encode()
    assert len(expected) > 65536
    created = send("commit", "ticket_create_file", {"path": path, "draft_id": draft})
    assert target.read_bytes() == expected and created["version"] == hashlib.sha256(expected).hexdigest()
    replacement = send("replace", "ticket_stage_text", dict(args, text="改后", kind="replacement"))
    # Version validation still applies to staged text and repeated matches cannot be edited.
    patch = {"path": path, "draft_id": replacement["draft_id"], "old_text": "多行文本",
             "expected_version": "0"*64}
    send("stale", "ticket_apply_patch", patch, fail=True)
    send("ambiguous", "ticket_apply_patch", dict(patch, expected_version=created["version"]), fail=True)
    assert target.read_bytes() == expected
    changed = send("finish-patch", "ticket_apply_patch", dict(patch, expected_version=created["version"], old_text="final-tag"))
    modified = (segment * 4 + "改后").encode()
    assert target.read_bytes() == modified and changed["version"] == hashlib.sha256(modified).hexdigest()
