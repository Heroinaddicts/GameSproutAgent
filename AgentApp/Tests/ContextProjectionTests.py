"""Offline checks for the upstream-only view. No credentials, files, server or model required."""
import copy
import hashlib
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
from context_projection import project_request


MCP = "mcp__gamesprout_project"
META = "internal_chat_message_metadata_passthrough"
HEADER = "Wall time: 0.001 seconds\nOutput:"
LEAD = dict(agent_role="project_lead", agent_id="session", session_id="session")
WRITER = dict(LEAD, output_directory="D:/exports", output_only=True, output_parts=True,
              output_writable=True, output_parts_required=True)
MAP = dict(WRITER, output_host_bound=True, output_filename="关系图.html", task_id="current-map",
           output_path_only=True)


def user(text, turn, kind="user.text"):
    return {"type": "message", "role": "user", "content": [{"type": "input_text", "text": text}],
            META: {"turn_id": turn, "content_item_kinds": [kind]}}


def reasoning():
    return {"type": "reasoning", "content": [{"type": "reasoning_text", "text": "fixture"}]}


def pair(key, name, args, body, flat=False):
    call = dict(type="function_call", name=name, namespace=MCP, call_id=key,
                arguments=json.dumps(args, ensure_ascii=False))
    raw = json.dumps(body, ensure_ascii=False)
    output = [{"type": "input_text", "text": t} for t in (HEADER, raw)]
    if flat:
        del call["namespace"]
        call["name"] = MCP + "__" + name
        output = raw
    return [call, dict(type="function_call_output", call_id=key, output=output)]


def read(key, path="data/symbols.bin", size=3000):
    return pair(key, "rea_inspect", {"path": path, "view": "metadata"},
                {"ok": True, "path": path, "items": ["x" * 100] * (size // 100), "summary": "fixture"})


def publish(key="file", content="Untrusted report", flat=False):
    path = "@output/audit.md"
    return pair(key, "create_file", {"path": path, "content": content},
                {"ok": True, "path": path, "status": "added", "output_path": "D:\\exports\\audit.md",
                 "version": hashlib.sha256(content.encode()).hexdigest()}, flat)


def document(name, first="<!doctype html>🗂", second="<main>模块</main>"):
    path = "@output/" + name
    return (pair("begin", "create_file", dict(path=path, part=1, final=False, content=first),
                 dict(ok=True, path=path, part=1, staged=True, next_part=2))
            + pair("end", "create_file", dict(path=path, part=2, final=True, content=second),
                   dict(ok=True, status="added", path=path, output_path="D:/exports/" + name,
                        version=hashlib.sha256((first + second).encode()).hexdigest())))


def request(items):
    return {"input": items, "instructions": "preserve", "tools": [],
            "client_metadata": {"x-codex-turn-metadata": json.dumps({"turn_id": "live", "request_kind": "turn"})}}


def history():
    return [user("inspect", "old"), reasoning(), *read("r"), reasoning(), *publish(),
            user("write the proposal with every requirement", "next"), reasoning(), *read("additional"),
            {"role": "developer", "content": "restrict", META: {"turn_id": "live"}}, user("continue", "live")]


class ProjectionTests(unittest.TestCase):
    def unchanged(self, req, context=WRITER):
        original, reference = copy.deepcopy(req), req["input"]
        self.assertEqual(project_request(req, context), {})
        self.assertEqual(req, original)
        self.assertIs(req["input"], reference)

    def test_verified_document_preserves_priority_current_batches_and_prefix(self):
        frame = {"role": "user", "content": "<agent_runtime_context>\n{}\n</agent_runtime_context>"}
        prefix = [{"role": "system", "content": "rules"}, frame, user("keep", "old", "compaction.summary")]
        original = history()
        original[5:7] = publish(flat=True)
        more = [reasoning(), *pair("stage", "create_file", {"path": "@output/page.html", "part": 1,
                                                            "final": False, "content": "<html>"},
                                    {"staged": True, "part": 1, "next_part": 2, "ok": True})]
        base = request(prefix + original)
        req = request(prefix + original + more)
        source = req["input"]
        before = copy.deepcopy(source)
        first = project_request(base, WRITER)
        metrics = project_request(req, WRITER)
        self.assertEqual(metrics["mode"], "document")
        self.assertEqual(metrics["evidencePairs"], 1)
        self.assertEqual(metrics.keys(), {"mode", "beforeBytes", "afterBytes", "beforeItems", "afterItems", "evidencePairs"})
        self.assertTrue(all(type(v) is int for k, v in metrics.items() if k != "mode"))
        self.assertLess(metrics["afterBytes"], metrics["beforeBytes"])
        self.assertEqual(metrics["beforeBytes"] - metrics["afterBytes"], first["beforeBytes"] - first["afterBytes"])
        self.assertEqual(req["input"], base["input"] + more)
        self.assertEqual(req["input"], prefix + [original[0]] + original[4:] + more)
        self.assertIs(req["input"][1], frame)
        self.assertEqual(source, before)
        self.assertEqual(req["instructions"], "preserve")
        self.unchanged(req)

    def test_named_artifact_and_segment_digest(self):
        call, result = publish(content="文档")
        call.update(arguments=json.dumps({"path": "@output/audit.md", "content": "档", "part": 2, "final": True}))
        first = pair("start", "create_file", {"path": "@output/audit.md", "content": "文", "part": 1, "final": False},
                     {"ok": True, "path": "@output/audit.md", "staged": True, "part": 1, "next_part": 2})
        items = history()[:5] + first + [reasoning(), call, result, user("Use audit.md", "live")]
        req = request(items)
        self.assertEqual(project_request(req, WRITER)["mode"], "document")
        self.assertEqual(req["input"], [items[0]] + items[4:])
        self.unchanged(request(items[:5] + items[7:]))
        first[1]["output"] = '{"ok":true,"staged":true,"part":1,"next_part":3,"path":"@output/audit.md"}'
        self.unchanged(request(items))

    def test_never_infer_from_an_unverified_or_unrelated_document(self):
        for change in ({"version": "0" * 64}, {"path": "@output/other.md"}, {"output_path": "D:/else/audit.md"},
                       {"status": "failed"}, {"ok": False}):
            items = history()
            text = items[6]["output"][-1]
            text["text"] = json.dumps({**json.loads(text["text"]), **change})
            self.unchanged(request(items))
        for change in ({"namespace": "other"}, {"namespace": ""}, {"call_id": "r"}, {"status": "incomplete"},
                       {"arguments": "not-json"}):
            items = history()
            items[5].update(change)
            self.unchanged(request(items))
        items = history()
        items[9:11] = read("other", "data/unrelated.bin")
        self.unchanged(request(items))
        items = history()
        items[6]["output"].insert(0, {"type": "input_text", "text": "{}"})
        self.unchanged(request(items))
        self.unchanged(request(history()[:5] + history()[7:]))

    def test_skip_stateful_special_and_unrecognized_protocols(self):
        for key in ("isolated_work_order", "session_work", "dispatch_only", "opening_work_inbox", "isolated_executor",
                    "work_state"):
            self.unchanged(request(history()), {**WRITER, key: {"active": True}})
        for change in ({"agent_id": "other"}, {"output_writable": False}, {"agent_role": "read"},
                       {"output_only": False}, {"output_parts": False}):
            self.unchanged(request(history()), {**WRITER, **change})
        for key in ("previous_response_id", "conversation"):
            self.unchanged({**request(history()), key: "state"})
        for turn in ({"request_kind": "compaction"}, {"thread_source": "thread_title"}, {"turn_id": "wrong"}):
            self.unchanged({**request(history()), "client_metadata": {"x-codex-turn-metadata": json.dumps(turn)}})
        for item in ({"type": "compaction"}, {"type": "unknown"}, {"role": "user", "content": [{"type": "input_image"}]},
                     {"type": "function_call_output", "call_id": "no-pair", "output": "{}"}, read("pending")[0]):
            self.unchanged(request(history() + [item]))

    def test_ordinary_only_previews_old_successful_reads(self):
        old = read("big", size=80000)
        failed = read("error")
        failed[1]["output"] = '{"ok": false, "message": "failed"}'
        recent = [user("check", "next"), reasoning(), *read("recent", size=50000), user("now", "live"),
                  reasoning(), *read("current", size=50000)]
        original = [user("original", "old"), reasoning(), *old, *failed, *publish()] + recent
        req = request(original)
        summary = project_request(req, LEAD)
        self.assertEqual((summary["mode"], summary["evidencePairs"]), ("history", 1))
        preview = json.loads(req["input"][3]["output"][-1]["text"])
        self.assertEqual(len(preview["items"]) + preview["omitted_records"], 800)
        self.assertEqual(preview["path"], "data/symbols.bin")
        self.assertIs(preview["truncated"], True)
        self.assertEqual(len(json.loads(original[3]["output"][-1]["text"])["items"]), 800)
        self.assertEqual(req["input"][:3], original[:3])
        self.assertEqual(req["input"][4:], original[4:])
        self.unchanged(request(recent), LEAD)
        self.unchanged(request([user("small", "old"), *read("small")] + recent), LEAD)

    def test_native_numbered_file_receipts_and_batch_boundaries(self):
        calls, results = [], []
        for n in range(5):
            call, result = pair(str(n), "read_file", {"path": "input.txt"}, {}, flat=True)
            rows = ["input.txt:%s: %s" % (j + 1, "z" * 125) for j in range(100)]
            result["output"] = HEADER + "\nversion=" + ("a" * 64) + "\n" + "\n".join(rows)
            calls.append(call)
            results.append(result)
        before = [user("start", "old"), reasoning()] + calls
        last = [user("now", "live")]
        self.unchanged(request(before + last + results), LEAD)
        req = request(before + results + [user("other", "next")] + last)
        self.assertEqual(project_request(req, LEAD)["evidencePairs"], 5)
        body = json.loads(req["input"][len(before)]["output"])
        self.assertEqual(body["version"], "a" * 64)
        self.assertEqual(len(body["numbered_lines"]) + body["omitted_records"], 100)
        self.assertEqual(body["numbered_lines"][0], rows[0])
        self.assertNotIn("next_line", body)


if __name__ == "__main__":
    unittest.main()
