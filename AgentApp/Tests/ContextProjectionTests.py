"""Offline checks for the upstream-only view. No credentials, files, server or model required."""
import copy
import hashlib
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
from context_projection import confirmed_path, project_request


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
    def test_interactive_map_reuses_adjacent_verified_design_without_user_tool_hints(self):
        design = document("原策划.html")
        linked = dict(MAP, output_document_sources=["原策划.html"])
        start = [user("写策划", "old")]
        reads = [reasoning(), *read("evidence", size=80000)]
        current = [user("给我一个连连看那样的设计图，点进去就是具体策划案", "live")]
        for resume in ([], [user("续写", "resumed")]):
            published = design[:2] + resume + design[2:]
            req = request(start + reads + published + current)
            original = copy.deepcopy(req)
            self.assertEqual(project_request(req, linked)["mode"], "document")
            self.assertEqual(req["input"], start + published + current)
            self.assertIsNone(confirmed_path(original, MAP))
        self.unchanged(request(start + reads + design + current), WRITER)
        self.unchanged(request(start + reads + design + current), MAP)
        self.unchanged(request(start + reads + design + [user("换一个项目", "next")] + current), MAP)
        self.unchanged(request(start + reads + design[:-2] + current), linked)
        design[1]["output"][-1]["text"] = '{"ok":true,"staged":true,"next_part":8}'
        self.unchanged(request(start + reads + design + current), linked)

    def test_path_reply_requires_current_receipt_and_verified_restored_prefix(self):
        parts = document("关系图.html")
        stale = request([user("上次生成", "old"), *parts])
        self.assertIsNone(confirmed_path(stale, MAP))
        req = request([user("制作图", "old"), *parts[:2], user("继续", "live"), *parts[2:]])
        first = json.loads(parts[0]["arguments"])["content"]
        draft = dict(next_part=2, path="@output/关系图.html", tail=first, utf16_units=len(first.encode("utf-16-le"))//2)
        restored = dict(MAP, output_draft=draft)
        self.assertEqual(confirmed_path(req, restored), "D:/exports/关系图.html")
        for change in ({"path":"@output/old.html"},{"next_part":3},{"tail":"unknown"},{"utf16_units":0}):
            self.assertIsNone(confirmed_path(req, dict(MAP, output_draft={**draft, **change})))
        self.assertIsNone(confirmed_path(request(req["input"][3:]), restored))
        self.assertIsNone(confirmed_path(req, MAP))
        parts[1]["output"][-1]["text"] = '{"ok":false}'
        self.assertIsNone(confirmed_path(req, restored))

    def test_text_publication_uses_protocol_evidence_not_a_suffix_list(self):
        for filename in ("报告.markdown", "说明.rst", "流程图.mmd", "README"):
            with self.subTest(filename=filename):
                parts = document(filename, "第一部分\n", "结语")
                context = dict(MAP, output_filename=filename)
                submitted = request([user("提交文档", "live"), *parts])
                self.assertEqual(confirmed_path(submitted, context), "D:/exports/" + filename)
                start, finish = user("整理报告", "old"), user("修订报告", "live")
                revised = request([start, *read("evidence"), *parts, finish])
                self.assertEqual(project_request(revised, dict(context, output_document_revision=True,
                                                                output_document_sources=[filename]))
                                 .get("evidencePairs"), 1)
                self.assertEqual(revised["input"], [start, *parts, finish])
        for name in (".", "..", "../invalid", "sub/other", "sub\\other", "invalid\0name"):
            req = request([user("提交文档", "live"), *document(name)])
            self.assertIsNone(confirmed_path(req, dict(MAP, output_filename=name)))
        for malformed in ({"content": ["正文"]}, {"content": None}, {"content": ""}):
            parts = document("正文.md")
            parts[0]["arguments"] = json.dumps({**json.loads(parts[0]["arguments"]), **malformed})
            req = request([user("提交文档", "live"), *parts])
            self.assertIsNone(confirmed_path(req, dict(MAP, output_filename="正文.md")))

    def test_one_shot_source_requires_a_matching_publication_in_the_host_chain(self):
        original = user("分析并出报告", "old")
        current = user("修订这份文档", "live")
        source = publish()
        items = [original, *read("old"), *source, current]
        linked = dict(MAP, output_document_revision=True, output_document_sources=["audit.md"])
        req = request(items)
        self.assertEqual(project_request(req, linked).get("evidencePairs"), 1)
        self.assertEqual(req["input"], [original, *source, current])
        self.unchanged(request(items), dict(linked, output_document_sources=[]))
        self.unchanged(request(items), dict(linked, output_directory="D:/else"))
        for change in ({"staged": True}, {"version": "0" * 64}):
            broken = copy.deepcopy(items)
            result = broken[-2]["output"][-1]
            result["text"] = json.dumps({**json.loads(result["text"]), **change})
            self.unchanged(request(broken), linked)

    def test_map_previews_older_analysis_and_keeps_all_published_parts(self):
        historical = [user("分析", "analysis"), *read("bulk", size=80000)]
        published = document("原策划.html")
        linked = dict(MAP, output_document_sources=["原策划.html"])
        current = [user("生成模块关系图", "live")]
        for source in ([], read("recent")):
            req = request(historical + [user("生成方案", "design")] + source + published + current)
            metrics = project_request(req, linked)
            self.assertEqual(metrics["evidencePairs"], 1 + len(source)//2)
            self.assertGreater(metrics["beforeBytes"] - metrics["afterBytes"], 70000)
            self.assertEqual(req["input"][-5:], published + current)
            self.assertTrue(json.loads(req["input"][2]["output"][-1]["text"])["truncated"])
            self.unchanged(req, linked)

    def test_host_linked_retries_preserve_every_user_message_without_matching_prose(self):
        linked = dict(MAP, output_document_revision=True, output_document_sources=["源文档.rst"])
        first = user("准备资料", "original")
        published = document("源文档.rst")
        retries = [user(f"第 {i} 次补充\n不同的正文 {i}", str(i)) for i in range(12)]
        current = [user("最终要求", "live")]
        tail = published + retries + current
        start = [first, *read("source")]
        req = request(start + tail)
        self.assertEqual(project_request(req, linked).get("evidencePairs"), 1)
        self.assertEqual(req["input"], [first] + tail)
        for sources in ([], ["别处.rst"], ["未交付.md", "源文档.rst"], ["源文档.rst"] * 9,
                        "源文档.rst", [None]):
            self.unchanged(request(start + tail), dict(linked, output_document_sources=sources))
        self.unchanged(request(start + tail), dict(linked, output_host_bound=False))
        for interruption in ([{"role": "assistant", "content": "新的答复"}],
                             read("new-tool", "different"), read("same-source")):
            for prompt in (current, [user("继续修订源文档.rst", "live")]):
                self.unchanged(request(start + published + retries + interruption + prompt), linked)

    def test_map_reuses_only_one_verified_report_before_the_design(self):
        prefix = [user("前序", "36"), *read("before"), *publish("before-report"),
                  user("分析后发布审计报告", "37")]
        evidence = [item for i in range(93) for item in read(f"evidence-{i}", size=4000)]
        report = publish("audit", "已核实的审计报告")
        follow = [user("用上述结论制作策划案", "38")]
        follow += [item for i in range(10) for item in read(f"verify-{i}", size=2000)]
        follow += [user("继续", "39"), user("重试", "40"), user("生成分段 HTML", "41")]
        design = []
        path, text = "@output/方案.html", ""
        for n in range(1, 6):
            section = f"<section>模块{n}</section>"
            text += section
            receipt = (dict(staged=True, part=n, next_part=n+1) if n < 5 else
                       dict(status="added", output_path="D:/exports/方案.html", version=hashlib.sha256(text.encode()).hexdigest()))
            design += pair(f"section-{n}", "create_file", dict(path=path, part=n, final=n==5, content=section),
                           dict(ok=True, path=path, **receipt))
        current = [user("画模块关系图", "live")]
        req = request(prefix + evidence + report + follow + design + current)
        original = copy.deepcopy(req["input"])
        source = req["input"]
        linked = dict(MAP, output_document_sources=["方案.html"])
        metrics = project_request(req, linked)
        self.assertEqual(metrics["evidencePairs"], 93)
        self.assertEqual(req["input"], prefix + report + follow + design + current)
        self.assertEqual(source, original)
        self.unchanged(req, linked)
        # The diagram is itself an HTML publication. A correction, including a
        # retry after a rejected tool call, must not reinflate the 93 old reads.
        diagram = [user("画模块关系图", "map"), *document("模块关系图.html")]
        correction = [user("我要的是关系拓扑图", "edit")]
        chain = ["方案.html", "模块关系图.html"]
        revision = dict(MAP, output_document_revision=True, output_document_sources=chain)
        for tail in ([user("我要的是关系拓扑图", "live")], correction + [user("继续", "live")]):
            retained = report + follow + design + diagram + tail
            revised = request(prefix + evidence + retained)
            self.assertEqual(project_request(revised, revision)["evidencePairs"], 93)
            self.assertEqual(revised["input"], prefix + retained)
            self.assertIsNone(confirmed_path(revised, revision))
            # A prior failed map request contained the same first line plus
            # pasted instructions. Both user messages must survive the replay.
            retry = [user("画模块关系图\n旧参数示例", "failed")]
            kept = report + follow + design + retry + diagram + tail
            repeated = request(prefix + evidence + kept)
            self.assertEqual(project_request(repeated, revision)["evidencePairs"], 93)
            self.assertEqual(repeated["input"], prefix + kept)
        # A layout change after a second publication must keep the whole
        # design and both maps without pulling in all original evidence.
        def version(name):
            parts = document(name)
            for item in parts:
                item["call_id"] += name
            return [user("我要的是关系拓扑图", "topology-" + name), *parts]

        second = version("模块关系图-2.html")
        layout = "调整一下，拓扑图在屏幕左边，点击具体的，在右边显示策划案\n细化每一项"
        failed = [user(layout, "failed-layout"), user(layout, "retried-layout")]
        history = report + follow + design + retry + diagram + correction + [
            user("引用标签\n我要的是关系拓扑图", "copied"), user("我要的是关系拓扑图", "edit-again")]
        for names in (["模块关系图-2.html"], ["模块关系图-2.html", "模块关系图-3.html"], ["别的图-2.html"],
                      ["交互说明.md", "实施清单.txt", "成果汇总.htm"]):
            versions = [item for name in names for item in version(name)]
            associated = dict(revision, output_document_sources=chain + names)
            for end in ([user(layout, "live")], failed + [user("继续", "live")]):
                keep = history + versions + end
                again = request(prefix + evidence + keep)
                self.assertEqual(project_request(again, associated).get("evidencePairs"), 93)
                self.assertEqual(again["input"], prefix + keep)
                self.unchanged(again, associated)
        # Resuming an interrupted document must reuse the last verified delivery,
        # without treating the staged suffix as a new publication.
        filename = "季度评审纪要.md"
        target = "@output/" + filename
        sections = ("# 会议纪要 🗒\n", "## 交付安排\n")
        staged = []
        for n, content in enumerate(sections, 1):
            staged += pair(f"draft-{n}", "create_file",
                           dict(path=target, part=n, final=False, content=content),
                           dict(ok=True, path=target, part=n, staged=True, next_part=n+1))
        draft = dict(path=target, next_part=3, tail="".join(sections),
                     utf16_units=len("".join(sections).encode("utf-16-le")) // 2)
        resume = dict(revision, output_filename=filename, output_draft=draft,
                      output_document_sources=chain + ["发布范围说明.txt"])
        earlier = history + version("发布范围说明.txt") + [user("整理为会议纪要", "draft")]
        continued = [user("继续", "live"), reasoning()]
        keep = earlier + staged + continued
        resumed = request(prefix + evidence + keep)
        self.assertEqual(project_request(resumed, resume).get("evidencePairs"), 93)
        self.assertEqual(resumed["input"], prefix + keep)
        self.assertIsNone(confirmed_path(resumed, resume))
        for change in (dict(next_part=2), dict(utf16_units=0), dict(tail="不一致"), dict(path="@output/别处.md")):
            self.unchanged(request(prefix + evidence + keep), dict(resume, output_draft={**draft, **change}))
        wrong = copy.deepcopy(staged)
        wrong[1]["output"][-1]["text"] = json.dumps(dict(ok=True, path=target, part=1, staged=True, next_part=3))
        for interrupted in (wrong, staged[:2] + read("between") + staged[2:], staged + read("later")):
            self.unchanged(request(prefix + evidence + earlier + interrupted + continued), resume)
        bad = copy.deepcopy(second)
        bad[-1]["output"][-1]["text"] = '{"ok":false}'
        unrelated_task = [user("撰写另一个任务的说明", "other"), *second[1:]]
        answered = [{"role": "assistant", "content": "此前请求已经完成。"}, *second]
        deep = [item for n in range(10) for item in version(f"旧交付{n}.md")]
        for unrelated, sources in ((unrelated_task, ["模块关系图-2.html"]),
                                   (bad, chain + ["模块关系图-2.html"]),
                                   (read("interposed") + second, chain + ["模块关系图-2.html"]),
                                   (answered, chain + ["模块关系图-2.html"]),
                                   (deep, [f"旧交付{n}.md" for n in range(2, 10)]),
                                   (bad + version("重新发布.md"), chain + ["模块关系图-2.html", "重新发布.md"])):
            mixed = request(prefix + evidence + history + unrelated + [user(layout, "live")])
            self.unchanged(mixed, dict(revision, output_document_sources=sources))
        # Without the host's topic binding, "continue" cannot link two unrelated tasks.
        self.unchanged(request(prefix + evidence + retained), MAP)
        self.unchanged(request([user("生成", "old"), *read("r", size=90000), *document("设计.html"),
                                user("画模块关系图", "failed"), {"role":"assistant", "content":"已答复"},
                                user("画模块关系图", "live")]), MAP)
        corrupt = copy.deepcopy(diagram)
        corrupt[-1]["output"][-1]["text"] = '{"ok":false}'
        self.unchanged(request(prefix + evidence + report + follow + design + corrupt + correction +
                               [user("继续", "live")]), revision)
        # A broken digest, unrelated verification, or an untrusted hint must
        # not enable report-level removal. Ordinary previews keep tool pairs.
        report[1]["output"][-1]["text"] = '{"ok":false}'
        broken = request(prefix + evidence + report + follow + design + current)
        project_request(broken, linked)
        self.assertEqual(len(broken["input"]), len(original))
        other = request(prefix + evidence + publish("audit") +
                        [user("另一项检查", "38"), *read("other", "different.bin"), follow[-1]] + design + current)
        count = len(other["input"])
        project_request(other, linked)
        self.assertEqual(len(other["input"]), count)
        self.unchanged(request(original), WRITER)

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
        # A standalone report from an independent task does not prove continuity
        # with a later chain of host-managed document publications.
        unrelated = [user("完成一项独立分析", "old"), *read("unrelated"), *publish(),
                     user("起草新项目的说明", "new"), *document("新项目说明.md"), user("完善说明", "live")]
        self.unchanged(request(unrelated), dict(MAP, output_document_revision=True,
                                                output_document_sources=["新项目说明.md"]))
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

    def test_dense_old_pages_share_one_task_budget_and_have_stable_prefixes(self):
        pages = [user("old", "first")]
        for n in range(100):
            pages += [reasoning(), *read(str(n), size=1000)]
        pages += publish()
        recent = [user("recent", "second"), *read("last", size=64000)]
        live = [user("new", "live"), *read("active", size=70000)]
        original = pages + recent + live
        pristine = copy.deepcopy(original)
        req = request(original)
        metric = project_request(req, LEAD)
        self.assertEqual(metric.get("evidencePairs"), 100)
        self.assertGreater(metric["beforeBytes"] - metric["afterBytes"], 50000)
        self.assertEqual(original, pristine)
        for pos, (old, new) in enumerate(zip(original, req["input"], strict=True)):
            if old["type"] == "function_call_output" and old["call_id"].isdigit():
                self.assertEqual({**new, "output": old["output"]}, old)
                body = json.loads(new["output"][-1]["text"])
                self.assertEqual(len(body["items"]) + body["omitted_records"], 10)
                self.assertTrue(body["items"])
                self.assertTrue(body["truncated"])
            else:
                self.assertEqual(new, old, pos)
        self.unchanged(req, LEAD)
        enlarged = request(original + read("more"))
        project_request(enlarged, LEAD)
        self.assertEqual(enlarged["input"][:len(original)], req["input"])
        later = request(pages + recent + [user("another task", "third"), *read("newer", size=90000)] + live)
        project_request(later, LEAD)
        self.assertEqual(later["input"][:len(pages)], req["input"][:len(pages)])

    def test_uncertain_historical_evidence_remains_intact(self):
        for change in ({"path": "other"}, {"error": "bad"}, {"ok": False}):
            old = read("a", size=80000)
            out = old[1]["output"][-1]
            out["text"] = json.dumps({**json.loads(out["text"]), **change})
            self.unchanged(request([user("a", "old"), *old, user("b", "next"), user("c", "live")]), LEAD)
        items = [user("a", "old"), *read("large", size=80000), user("b", "next"), user("c", "live")]
        for key, value in (("thread_id", "other-thread"), ("project_id", "other-project")):
            items[0][META][key] = value
            req = request(items)
            req["client_metadata"]["x-codex-turn-metadata"] = {"turn_id":"live", "thread_id":"current"}
            self.unchanged(req, dict(LEAD, project_id="project"))
            del items[0][META][key]

    def test_keep_all_messages_from_the_most_recent_native_turn(self):
        recent = [user("one", "next"), *read("recent", size=70000), user("two", "next")]
        req = request([user("old", "old"), *read("large", size=80000), *recent, user("now", "live")])
        self.assertEqual(project_request(req, LEAD)["evidencePairs"], 1)
        self.assertEqual(req["input"][3:-1], recent)

    def test_receipt_replay_verifies_directory_digest_pairing_and_parts_without_disk(self):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        try:
            from ReplayDocumentContext import receipt_document
        finally:
            sys.path.pop(0)
        directory = Path.cwd() / "fixture-output"
        parts = document("example.txt")
        output = parts[-1]["output"][-1]
        output["text"] = json.dumps({**json.loads(output["text"]), "output_path": str(directory / "example.txt")})
        data = {"one": (0, 0, [], parts[:2]), "two": (1, 1, [], parts[2:])}
        with patch.object(Path, "read_bytes", side_effect=AssertionError("unexpected disk read")):
            self.assertEqual(receipt_document(data, directory), directory / "example.txt")
            with self.assertRaises(ValueError):
                receipt_document(data, directory / "other")
            for change in ({"call_id": "another"}, {"namespace": "foreign"},
                           {"arguments": json.dumps({**json.loads(parts[0]["arguments"]), "content": "changed"})}):
                with patch.dict(parts[0], change), self.assertRaises(ValueError):
                    receipt_document(data, directory)


if __name__ == "__main__":
    unittest.main()
