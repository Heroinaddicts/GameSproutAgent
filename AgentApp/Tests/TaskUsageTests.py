"""Budget and no-charge rejection tests. Both HTTP endpoints are isolated loopback fixtures."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from datetime import datetime
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from threading import Event
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).parent))
from DeepSeekFineCountTests import harness
from BudgetRelayTests import encode, read_facts, request, ticket_call_policy
MODULE = Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"
sys.path.insert(0, str(MODULE))
import budget_guard
from task_usage import BudgetRejected, Ledger, identity, policy, price


FLASH = "deepseek-flash"
PRO = "deepseek-v4-pro"


def at(s):
    return int(datetime.fromisoformat(s + "+08:00").timestamp())


OFF = at("2026-12-14T19:52:21")
PEAK = at("2026-12-14T11:00:00")


def row(now, hits=0):
    return dict(time_unix=now, model=FLASH, input=6000, cached=hits, output=500)


class UsageTests(unittest.TestCase):
    def test_lost_first_reservation_store_is_not_an_empty_ledger(self):
        ledger = Ledger(self.path)
        args = ("first", FLASH, (1,0,0), False, 6000, 500, OFF)
        ledger.reserve(*args)
        with self.assertRaises(BudgetRejected):
            Ledger(self.path).reserve(*args)
        # No settlement yet. Only the sidecar contains the outstanding hold.
        saved = ledger.holds.with_suffix(".saved")
        ledger.holds.rename(saved)
        with self.assertRaises(BudgetRejected):
            Ledger(self.path).reserve(*args)
        self.assertFalse(ledger.holds.exists())
        saved.rename(ledger.holds)
        with self.assertRaises(BudgetRejected):
            Ledger(self.path).reserve(*args)

    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)
        self.path = self.root / "journal"

    def test_prices_and_boundaries(self):
        self.assertEqual(price(FLASH, OFF, 851323, 618624, 16006), 309095480)
        self.assertEqual(price(FLASH, PEAK, 100, 50, 10), 182000)
        self.assertEqual(price(PRO, PEAK, 100, 50, 10), 735000)
        self.assertEqual(price(PRO, at("2026-10-01T10:30"), 100, 50, 10), 367500)
        self.assertEqual(price(FLASH, at("2026-12-14T12:00"), 100, 50, 10), 91000)
        self.assertEqual(price(FLASH, at("2026-12-13T10:00"), 100, 50, 10), 91000)
        self.assertIsNone(price(FLASH, OFF, 100, 101, 10))
        self.assertIsNone(price("local", OFF, 100, 20, 10))

    def test_inflight_restarts_retries_and_day(self):
        ledger = Ledger(self.path)
        cap = (2, 1, 1)
        t = ledger.reserve("a", FLASH, cap, False, 6000, 500, OFF)
        with self.assertRaisesRegex(BudgetRejected, "今日预算"):
            ledger.reserve("b", FLASH, cap, False, 6000, 500, OFF)
        ledger.finish(t, None)
        t = ledger.reserve("a", FLASH, cap, False, 6000, 500, OFF)
        result = ledger.finish(t, row(OFF))
        self.assertEqual(result["daily_cost_nano_cny"], 8_000_000)
        ledger = Ledger(self.path)
        with self.assertRaisesRegex(BudgetRejected, "今日预算"):
            ledger.reserve("b", FLASH, cap, False, 6000, 500, OFF)
        tomorrow = OFF + 86400
        t = ledger.reserve("a", FLASH, cap, True, 6000, 500, tomorrow)
        with self.assertRaisesRegex(BudgetRejected, "自动重试"):
            ledger.reserve("a", FLASH, cap, True, 1, 1, tomorrow)
        result = ledger.finish(t, row(tomorrow))
        self.assertEqual((result["requests"], result["retries"], result["daily_cost_nano_cny"],
                          result["cost_nano_cny"]), (2, 1, 8_000_000, 16_000_000))
        with self.assertRaisesRegex(BudgetRejected, "任务预算"):
            ledger.reserve("a", FLASH, cap, False, 6000, 500, tomorrow)
        with self.assertRaisesRegex(BudgetRejected, "自动重试"):
            Ledger(self.path).reserve("a", FLASH, cap, True, 1, 1, tomorrow)
        self.assertNotEqual(identity({"task_id":"one"}), identity({"task_id":"two"}))
        for v in (1.0, -2, True, "5"):
            with self.assertRaises(ValueError):
                policy({"retry_limit":v})

    def test_missing_usage_never_assumed_free(self):
        ledger = Ledger(self.path)
        t = ledger.reserve("a", FLASH, (1,0,0), False, 6000, 500, OFF)
        snap = ledger.finish(t, row(OFF, None))
        self.assertIsNone(snap["cached"])
        self.assertEqual(snap["unknown_requests"], 1)
        self.assertNotIn("cost_nano_cny", snap)
        with self.assertRaisesRegex(BudgetRejected, "任务预算"):
            Ledger(self.path).reserve("a", FLASH, (1,0,0), False, 6000, 500, OFF)
        with self.assertRaisesRegex(BudgetRejected, "无法估算"):
            ledger.reserve("a", "unknown", (0,1,0), False, 6000, 500, OFF)

    def test_output_recovery_uses_one_task_retry_and_requires_new_input(self):
        ledger = Ledger(self.path)
        source = ("execute",2,"origin","thread","next",b"a"*32)
        def reserve(*, proposal=source, retry=False, limit=1):
            return ledger.reserve("task",FLASH,(0,0,limit),retry,6000,500,OFF,recovery=proposal)
        with self.assertRaises(BudgetRejected):
            reserve(limit=0)
        first = reserve()
        ledger.finish(first,None)  # No POST. Both the hold and recovery claim must disappear.
        first = reserve()
        advanced = (*source[:-1],b"b"*32)
        ledger = Ledger(self.path)
        with self.assertRaises(BudgetRejected):
            reserve(proposal=advanced)
        self.assertFalse(ledger.claim_connection_retry("task",1))
        ledger.finish(first,dict(row(OFF),status="completed"))
        ledger = Ledger(self.path)
        for proposal in (source,(*source[:-2],"swapped",b"b"*32),("execute",3,*advanced[2:])):
            with self.assertRaises(BudgetRejected):
                reserve(proposal=proposal,limit=-1)
        with self.assertRaises(BudgetRejected):
            reserve(retry=True)
        next_call = reserve(proposal=advanced)
        totals = ledger.finish(next_call,dict(row(OFF),status="completed"))
        self.assertEqual((totals["requests"],totals["retries"]),(2,1))
        correction = reserve(retry=True,limit=2)
        ledger.finish(correction,dict(row(OFF),status="completed"))
        records = list(map(json.loads,self.path.read_bytes().splitlines()))
        self.assertEqual([r["retry"] for r in records],[True,False,True])

    def test_only_complete_unreleased_responses_attest_recovery(self):
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, target=0, assigned="execute") as h:
            req = dict(model=FLASH, input=[{"role":"user","content":"Continue."}],
                       client_metadata={"x-codex-turn-metadata":json.dumps(
                           dict(request_kind="turn",thread_id="small",turn_id="current"))})
            proof = dict(phase="response",delivery="response_complete",tools_released=False)
            for streaming in (False,True):
                for code in ("max_output_tokens","empty_output"):
                    h.response_body.update(status="completed",output=[],incomplete_details=None)
                    if code == "max_output_tokens":
                        h.response_body.update(status="incomplete",incomplete_details={"reason":code})
                    before = len(h.records)
                    status, response = h.request(dict(req,stream=streaming))
                    self.assertEqual((status,len(h.records)-before),(400,1),response)
                    self.assertEqual(response["error"]["code"],code)
                    self.assertEqual({k:response["error"][k] for k in proof},proof)
            history = list(map(json.loads,(h.root/"provider-usage.jsonl").read_bytes().splitlines()))
            self.assertEqual([r["retry"] for r in history],[False]*4)
            # A provider error is not a relay attestation, even with the same code.
            # This HTTP failure is returned before the unknown usage gets settled.
            h.response_status = 400
            h.response_body = {"error":dict(proof,code="empty_output",message="declined")}
            settled = Event()
            class Events(list):
                def append(self, event):
                    super().append(event)
                    if event.get("kind") == "task_usage":
                        settled.set()
            h.events = Events(h.events)
            status, response = h.request(req)
            self.assertTrue(settled.wait(5))
            self.assertEqual(status,400)
            self.assertFalse(proof.keys() & response["error"].keys())
            self.assertEqual(len(h.records),5)
            history = list(map(json.loads,(h.root/"provider-usage.jsonl").read_bytes().splitlines()))
            self.assertEqual([r["retry"] for r in history],[False]*5)
            self.assertIsNone(history[-1]["status"])

    def test_refusal_partial_stream_and_contradictory_snapshots_never_attest(self):
        final = dict(status="completed",id="safe",output=[])
        end = dict(type="response.completed",response=final)
        refusal = dict(type="message",role="assistant",content=[{"type":"refusal","refusal":"declined"}])
        for result in (dict(final,output=[refusal]),dict(final,error={"code":"empty_output"}),
                       dict(final,status="incomplete",incomplete_details={"reason":"content_filter"})):
            self.assertIsNone(budget_guard.terminal_evidence(result,None,set()))
        for events in ([], [end,end], [dict(type="response.created",response={"id":"other"}),end],
                       [dict(type="response.output_item.done",item=refusal),end],
                       [dict(type="response.failed",response=final),end]):
            wire = budget_guard.BufferedStream(b"".join(b"data: "+encode(e)+b"\n\n" for e in events))
            self.assertIsNone(budget_guard.terminal_evidence(final,wire,set()))

    def test_concurrent_output_recovery_never_reopens_unknown_attempt(self):
        source = ("review",3,"prior","thread","current",b"p"*32)
        def reserve(_):
            try:
                return Ledger(self.path).reserve("task",FLASH,(0,0,-1),False,6000,500,OFF,recovery=source)
            except BudgetRejected:
                return None
        with ThreadPoolExecutor(2) as pool:
            attempted = list(pool.map(reserve,range(2)))
        token, = [v for v in attempted if v]
        ledger = Ledger(self.path)
        totals = ledger.finish(token,dict(row(OFF,None),status=None))
        self.assertEqual((totals["retries"],totals["unknown_requests"]),(1,1))
        self.assertIsNone(reserve(0))
        with self.assertRaises(BudgetRejected):
            Ledger(self.path).reserve("task",FLASH,(0,0,-1),False,6000,500,OFF,
                                      recovery=(*source[:-1],b"q"*32))
        self.assertEqual(len(self.path.read_bytes().splitlines()),1)

    def test_partial_receipt_does_not_lower_the_hold_or_claim_confirmed_spending(self):
        ledger = Ledger(self.path)
        t = ledger.reserve("a", FLASH, (1,0,-1), False, 100, 100, OFF)
        snap = ledger.finish(t, dict(row(OFF,None), input=9000, output=100))
        self.assertNotIn("cost_nano_cny", snap)
        with self.assertRaisesRegex(BudgetRejected, "任务预算"):
            Ledger(self.path).reserve("a", FLASH, (1,0,-1), False, 300, 100, OFF)
        for invalid in (True, 1.5, None):
            with self.assertRaisesRegex(BudgetRejected, "无法估算"):
                ledger.reserve("a", FLASH, (1,0,-1), False, invalid, 100, OFF)

    def test_ordinary_restore_instructions_and_limits(self):
        context = dict(output_directory="/output", output_parts_required=True, output_only=True,
                       output_parts=True, output_writable=True, agent_id="s", session_id="s",
                       agent_role="project_lead", task_id="private-accounting",
                       output_draft=dict(next_part=3, path="@output/test.html", tail="untrusted text"))
        req = {"input":[{"role":"user","content":"继续"}],
               "tools":[{"type":"function","name":"create_file"}]}
        budget_guard.pin_agent_context(req, context, False)
        self.assertNotIn("private-accounting", str(req))
        self.assertIn("output_draft.next_part", req["instructions"])
        self.assertIn("only the next small section", req["instructions"])
        self.assertNotIn("short opening", req["instructions"])
        self.assertNotIn("part=1", req["instructions"])
        self.assertNotIn("untrusted text", req["instructions"])
        self.assertIn("保存在本机", budget_guard.ordinary_limit_hint(req, {}, context))

    def test_document_cursor_is_a_local_hint_not_a_permission(self):
        from ContextProjectionTests import MAP, document, request, user
        draft = dict(path="@output/" + MAP["output_filename"], next_part=16, tail="private body")
        facts = dict(MAP, output_draft=draft)
        def view(context, items):
            req = request([user("继续", "live"), *items])
            req["tools"] = [{"type":"function","name":"create_file"}]
            original = list(req["input"])
            budget_guard.pin_document_cursor(req, context)
            self.assertEqual(original, req["input"][:len(original)])
            return req["input"][len(original):]
        hint, = view(facts, [])
        self.assertIn('"part":16', hint["content"])
        self.assertNotIn("private body", hint["content"])
        self.assertNotIn(MAP["output_filename"], hint["content"])
        hint, = view(MAP, document(MAP["output_filename"])[:2])
        self.assertIn('"part":2', hint["content"])
        for invalid in (dict(output_writable=False), dict(output_host_bound=False),
                        dict(output_draft=dict(draft, next_part=True))):
            self.assertFalse(view({**facts, **invalid}, []))
        self.assertFalse(view(MAP, []))

    def test_document_instructions_are_host_bound_and_prefix_stable(self):
        from ContextProjectionTests import MAP, document, request, user
        def prepare(facts, extra=()):
            req = request([user("旧范例 @output/旧图.html", "old"), user("连连看那样的模块关系图", "live"), *extra])
            req["tools"] = [{"type":"function", "name":"create_file",
                             "parameters":{"type":"object","properties":{"path":{}, "content":{}}}}]
            budget_guard.bind_ordinary_guard(req, facts)
            budget_guard.pin_agent_context(req, facts, False)
            return req
        parts = document(MAP["output_filename"])
        first = prepare(MAP)
        guidance = first["instructions"]
        for token in ("output_filename", "next_part", "output_path", "历史", "only a short opening",
                      "only the next small section", "Do not plan or draft ahead"):
            self.assertIn(token, guidance)
        self.assertNotIn("Omit both", guidance)
        for token in ("HTML", "SVG", "href", "JavaScript", "布局", "页面", "关系图", "策划案"):
            self.assertNotIn(token, guidance + str(first["tools"]))
        self.assertNotIn("旧图.html", guidance)
        self.assertNotIn(MAP["output_filename"], guidance)
        self.assertNotIn("Supply path", guidance)
        self.assertIn("无需传 path", guidance)
        self.assertEqual(prepare(MAP, parts[:2])["instructions"], guidance)
        revision = dict(MAP, output_document_revision=True)
        updated = prepare(revision)["instructions"]
        self.assertEqual(updated, guidance)
        self.assertEqual(prepare(revision, parts[:2])["instructions"], updated)
        for filename in ("开发记录.md", "README", "审阅清单.csv"):
            other = prepare(dict(revision, output_filename=filename))
            self.assertEqual(other["instructions"], updated)
            self.assertEqual(other["tools"], first["tools"])
        schema = first["tools"][0]["parameters"]
        self.assertEqual(schema["required"], ["part","final","content"])
        self.assertNotIn("path", schema["properties"])
        self.assertNotIn("root", schema["properties"])
        # The adapter still checks the exact path after the relay binds it.
        budget_guard.check_output_action(parts[0], MAP)
        with self.assertRaises(budget_guard.ToolSelectionError):
            budget_guard.check_output_action(document("旧图.html")[0], MAP)
        for change in ({"output_only":False}, {"output_writable":False}, {"output_parts":False},
                       {"output_parts_required":False}, {"agent_id":"another"}, {"output_host_bound":1}):
            self.assertNotIn("无需传 path", prepare(dict(MAP, **change))["instructions"])
        with self.assertRaisesRegex(budget_guard.ToolSelectionError, "未发布文件"):
            budget_guard.check_output_action(parts[0], dict(MAP, output_only=False))
        with self.assertRaisesRegex(budget_guard.ToolSelectionError, "写入权限"):
            budget_guard.check_output_action(parts[0], dict(MAP, output_writable=False))

    def test_parts_need_a_live_output_grant_and_never_apply_to_project_paths(self):
        from ContextProjectionTests import MAP, request, user
        current = dict(agent_role="project_lead", agent_id="s", session_id="s", sandbox="workspace-write",
                       output_directory="D:/exports", output_only=False, output_parts=True, output_writable=True)
        base = dict(path="@output/progress", part=1, final=False, content="🗒"*16384)
        item = {"name":"create_file"}
        def check(ctx, args):
            budget_guard.check_output_action(item, ctx, args)
        for role in ("project_lead", "component_lead"):
            with self.subTest(role=role):
                ctx = dict(current, agent_role=role)
                check(ctx, base)
                check(ctx, dict(path="src/file", root="src", content="one piece"))
                check(ctx, dict(path="@output/brief.md", content="short"))
                for invalid in (dict(path="src/file"), dict(path="report.md"), dict(path="@output/nested/out"),
                                dict(root="src"), dict(path="@output/.."), dict(part=0), dict(part=True),
                                dict(content=base["content"] + "X"), dict(final=1)):
                    with self.assertRaises(budget_guard.ToolSelectionError):
                        check(ctx, {**base, **invalid})
                # A cached export-only declaration is rebuilt with project paths and optional sections.
                req = request([user("continue", "live")])
                req["tools"] = [{"type":"function", "name":"create_file"}]
                budget_guard.bind_ordinary_guard(req, MAP)
                budget_guard.bind_ordinary_guard(req, ctx)
                budget_guard.pin_agent_context(req, ctx, False)
                schema = req["tools"][0]["parameters"]
                self.assertEqual(schema["required"], ["path","content"])
                self.assertTrue({"part", "final", "root", "path", "content"} <= schema["properties"].keys())
                self.assertIn("next_part", req["instructions"])
                self.assertIn("@output/", req["instructions"])
                self.assertIn("Never use sections on project paths", req["instructions"])
                self.assertIn("Omit both part and final for short files", req["instructions"])
                self.assertIn("only a short opening", req["instructions"])
                self.assertNotIn("Ignore earlier staging", req["instructions"])
                # Reuse the same optional schema after the host withdraws the grant.
                budget_guard.bind_ordinary_guard(req, dict(ctx, output_parts=False))
                self.assertNotIn("next_part", str(req["tools"]))
                self.assertNotIn("section", str(req["tools"]))
                self.assertTrue({"root","path","content"} <= req["tools"][0]["parameters"]["properties"].keys())
                # A deferred declaration with no parameters must be expanded from the live grant.
                minimal = request([user("continue", "live")])
                minimal["tools"] = [{"type":"function","name":"create_file"}]
                budget_guard.bind_ordinary_guard(minimal, ctx)
                restored = minimal["tools"][0]["parameters"]
                self.assertTrue({"root","part","final","content","path"} <= restored["properties"].keys())
        for change in (dict(output_writable=False), dict(output_writable=1), dict(output_parts=False),
                       dict(output_parts=1), dict(output_directory=""), dict(agent_id="other"),
                       dict(sandbox="read-only"), dict(sandbox=None), dict(dispatch_only=True),
                       dict(session_work={"id":"a"}), dict(work_state={"workflow":{"stage":"explore"}}),
                       dict(isolated_work_order=True), dict(isolated_executor=True), dict(work_state={"workflow":{}}),
                       dict(opening_work_inbox=True), dict(agent_role="read"),
                       dict(agent_role="test"), dict(output_draft={"path":"@output/another", "next_part":2})):
            restricted = {k:v for k,v in {**current, **change}.items() if v is not None}
            with self.subTest(change=change), self.assertRaises(budget_guard.ToolSelectionError):
                check(restricted, base)

    def test_previous_document_menu_cannot_steer_a_project_turn(self):
        from ContextProjectionTests import MAP, document, request, user
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            policy = json.loads(h.policy.read_bytes())
            facts = policy["agents"]["component"]["pinnedContext"]
            facts.update(output_only=False, output_writable=True, output_directory=MAP["output_directory"],
                         sandbox="workspace-write", relative_directories=["src"])
            h.policy.write_bytes(budget_guard.encode(policy))
            previous = request([user("给我一张能点击的关系图", "old")])
            previous["tools"] = [{"type":"function","name":"create_file"}]
            budget_guard.bind_ordinary_guard(previous, MAP)
            cached = {"type":"additional_tools", "tools":previous["tools"]}
            req = request([cached, user("只解释这段代码", "live")])
            req["model"] = FLASH
            write = dict(document(MAP["output_filename"])[0], name=previous["tools"][0]["name"])
            h.response_body = {"status":"completed", "output":[write], "usage":{"input_tokens":2000,"output_tokens":120}}
            status, response = h.request(req)
            self.assertEqual(status, 400, response)
            self.assertEqual(len(h.records), 1)
            sent = h.records[0]["body"]
            self.assertFalse(sent["tools"], "A historical schema authorized a new tool")
            self.assertFalse(sent["input"][-2]["tools"])
            req["tools"] = [{"type":"function","name":"create_file"}]
            status, response = h.request(req)
            self.assertEqual(status,400,response)
            self.assertEqual(len(h.records),2)
            sent = h.records[-1]["body"]
            tool, = sent["tools"]
            self.assertNotIn("section", str(tool))
            self.assertNotIn(MAP["output_filename"], str(tool))
            self.assertNotIn("next_part", str(tool))
            self.assertIn("one call", sent["instructions"])
            schema = tool["parameters"]
            self.assertEqual(schema["required"], ["path","content"])
            self.assertEqual(schema["properties"]["root"]["enum"], ["src"])
            self.assertNotIn("pattern", schema["properties"]["path"])
            self.assertNotIn("maxLength", schema["properties"]["content"])
            self.assertIn("未发布文件", response["error"]["message"])
            for internal in ("分段", "HTML", "part", "final"):
                self.assertNotIn(internal, response["error"]["message"])
            # A current project declaration wins over the cached menu and
            # keeps its ordinary provider constraints.
            fields = {"root":{"type":"string"}, "path":{"type":"string","pattern":"^[a-z]+$"},
                      "content":{"type":"string","maxLength":4096}}
            req["tools"] = [{"type":"function","name":tool["name"],
                             "parameters":{"type":"object","properties":fields,"required":["path","content"]}}]
            budget_guard.bind_ordinary_guard(req, facts)
            current, = req["tools"]
            self.assertEqual(current["parameters"]["properties"]["path"]["pattern"], "^[a-z]+$")
            self.assertEqual(current["parameters"]["properties"]["content"]["maxLength"], 4096)

    def test_relay_rejects_before_generation_and_resets_between_tasks(self):
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            def task(task_id):
                data = json.loads(h.policy.read_bytes())
                data["agents"]["component"]["pinnedContext"]["task_id"] = task_id
                h.policy.write_text(json.dumps(data), encoding="utf-8")
            task("local-task-hash")
            req = {"model":FLASH, "input":"hello" * 4000, "max_output_tokens":128}
            h.routes.default.limits = (1, 0, -1)
            h.fine_body = {"input_tokens": 43000}
            status, body = h.request(req)
            self.assertEqual(status, 400)
            self.assertIn("任务预算", str(body))
            self.assertFalse([x for x in h.records if x["path"].endswith("/responses")])
            h.routes.default.limits = (20, 0, -1)
            h.response_body["usage"]["input_tokens_details"] = {"cached_tokens": 37000}
            for expected in (1, 2, 1):
                if expected == 1 and any(e["kind"] == "task_usage" for e in h.events):
                    task("second-task-hash")
                self.assertEqual(h.request(req)[0], 200)
                event = [e for e in h.events if e["kind"] == "task_usage"][-1]
                snap = event["task_usage"]
                self.assertEqual(snap["requests"], expected)
                self.assertEqual(snap["cached"], 37000 * expected)
                self.assertGreater(snap["cost_nano_cny"], 0)
                self.assertIn("bindingTask", event)
            self.assertNotIn("task-hash", str(h.records))
            self.assertNotIn("task-hash", (self.root / "provider-usage.jsonl").read_text())

    def test_interactive_map_uses_prior_design_then_closes_only_its_own_receipt(self):
        from ContextProjectionTests import MAP, document, read, request, user
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            policy = json.loads(h.policy.read_bytes())
            facts = policy["agents"]["component"]["pinnedContext"]
            facts.update(MAP, agent_id="component", session_id="component", agent_role="component_lead",
                         output_document_sources=["原策划.html"])
            h.policy.write_bytes(budget_guard.encode(policy))
            design, live = document("原策划.html"), document(MAP["output_filename"])
            for item in live:
                item["call_id"] = "new-" + item["call_id"]
            req = request([user("生成策划案", "old"), *read("bulk", size=80000), *design,
                           user("画一份能点击的模块关系图", "live")])
            req.update(model=FLASH, tools=[{"type":"function","name":"create_file"}])
            sent = []
            for index in (0, 2):
                # Older examples can lead the provider to echo a different name.
                # The next part follows the current tool declaration and omits path.
                args = json.loads(live[index]["arguments"])
                if index == 0:
                    args["path"] = "@output/原策划.html"
                else:
                    del args["path"]
                provider = dict(live[index], arguments=json.dumps(args))
                h.response_body = {"status":"completed", "output":[provider],
                                   "usage":{"input_tokens":2000, "output_tokens":120}}
                status, response = h.request(req)
                self.assertEqual(status, 200, response)
                self.assertEqual(len(h.records), len(sent) + 1)
                returned, = response["output"]
                self.assertEqual(json.loads(returned["arguments"]), json.loads(live[index]["arguments"]))
                self.assertEqual(dict(returned, arguments=provider["arguments"]), provider)
                body = h.records[-1]["body"]
                self.assertNotIn("output_document_sources", str(body))
                sent.append(body)
                self.assertNotIn("path", body["tools"][0]["parameters"]["properties"])
                self.assertIn("无需传 path", body["instructions"])
                self.assertNotIn("SVG", body["instructions"])
                self.assertIn(design[-1], body["input"])
                self.assertFalse(any(it.get("call_id") == "bulk" for it in body["input"]))
                req["input"].extend([returned, live[index+1]])
            self.assertEqual(sent[0]["instructions"], sent[1]["instructions"])
            self.assertEqual(sent[1]["input"][:len(sent[0]["input"])], sent[0]["input"])
            before = len(h.records)
            status, response = h.request(req)
            self.assertEqual(status, 200, response)
            self.assertEqual(len(h.records), before)
            self.assertEqual(response["output"][0]["content"][0]["text"], chr(96)+"D:/exports/关系图.html"+chr(96))

    def test_host_bound_text_document_json_uses_only_the_authorized_target(self):
        from ContextProjectionTests import MAP, request, user
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            policy = json.loads(h.policy.read_bytes())
            facts = policy["agents"]["component"]["pinnedContext"]
            facts.update(MAP, agent_id="component", session_id="component", agent_role="component_lead")
            req = request([user("保存这份说明", "live")])
            name = "create_file"
            req.update(model=FLASH, tools=[{"type":"function","name":name}])
            for filename, hint in (("README", {}), ("说明.txt", {"path":"上一版.TXT"}),
                                   ("清单.csv", {"path":"@output/旧文档.md"})):
                with self.subTest(filename=filename):
                    facts["output_filename"] = filename
                    h.policy.write_bytes(budget_guard.encode(policy))
                    args = dict(part=1, final=True, content="已核对的正文\n")
                    call = dict(type="function_call", name=name, call_id="write", arguments=json.dumps({**args, **hint}))
                    h.response_body = {"status":"completed", "output":[call],
                                       "usage":{"input_tokens":2000,"output_tokens":120}}
                    before = len(h.records)
                    status, response = h.request(req)
                    self.assertEqual(status, 200, response)
                    self.assertEqual(len(h.records), before + 1)
                    returned, = response["output"]
                    self.assertEqual(json.loads(returned["arguments"]), dict(args, path="@output/" + filename))

    def test_document_binding_rejects_unsafe_or_unbound_paths_without_retry(self):
        from ContextProjectionTests import MAP, document, request, user
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            policy = json.loads(h.policy.read_bytes())
            facts = policy["agents"]["component"]["pinnedContext"]
            bound = dict(facts, **MAP)
            bound.update(agent_id="component", session_id="component", agent_role="component_lead")
            call = document("旧图.html")[0]
            args = json.loads(call["arguments"])
            req = request([user("我要的是关系拓扑图", "live")])
            req.update(model=FLASH, tools=[{"type":"function","name":"create_file"},
                                                    {"type":"function","name":"read_file"}])
            invalid = [{"path":path} for path in ("@output/../x.html", "@output/nested/a.html",
                       "src/page.html", "D:/old.html", r"..\old.html", "app.py", "", None)]
            invalid.extend([{"root":"src"}, {"part":0}, {"final":1}, {"content":""}])
            cases = [({}, change, 1) for change in invalid]
            cases.extend((change, {}, 1) for change in ({"output_host_bound":False},
                         {"output_writable":False}, {"output_only":False}, {"output_parts":False},
                         {"output_parts_required":False}))
            # Binding and draft conflicts are known before asking a model.
            cases.extend((change, {}, 0) for change in ({"output_filename":"../other.html"},
                         {"output_filename":""}, {"output_filename":None},
                         {"output_draft":{"path":"@output/other.html", "next_part":2}}))
            for context, patch, requests in cases:
                with self.subTest(context=context, patch=patch):
                    policy["agents"]["component"]["pinnedContext"] = {**bound, **context}
                    h.policy.write_bytes(budget_guard.encode(policy))
                    bad = dict(call, arguments=json.dumps({**args, **patch}))
                    h.response_body = {"status":"completed", "output":[bad],
                                       "usage":{"input_tokens":2000,"output_tokens":120}}
                    before = len(h.records)
                    status, response = h.request(req)
                    self.assertEqual(status, 400, response)
                    self.assertNotIn("output", response)
                    if requests == 0:
                        self.assertIn("未写入文件", response["error"]["message"])
                    self.assertEqual(len(h.records), before + requests)

    def test_document_stream_validates_original_arguments_before_binding(self):
        import http.client
        from unittest.mock import patch
        from ContextProjectionTests import MAP, document, request, user
        from DeepSeekFineCountTests import Backend

        with harness(MODULE / "budget_guard.py", self.root, model=FLASH, window=1048576, target=0) as h:
            policy = json.loads(h.policy.read_bytes())
            facts = policy["agents"]["component"]["pinnedContext"]
            facts.update(MAP, agent_id="component", session_id="component", agent_role="component_lead",
                         output_filename="审阅记录.md", output_document_revision=True)
            h.policy.write_bytes(budget_guard.encode(policy))
            req = request([user("更新审阅记录", "live")])
            name = "create_file"
            req.update(model=FLASH, stream=True, tools=[{"type":"function","name":name}])
            args = dict(path="旧记录.md", part=1, final=True, content="# 旧记录.md 🌱")
            call = dict(type="function_call", name=name, id="item", call_id="write", arguments=json.dumps(args))
            changed = json.dumps(dict(args, path="另一份记录.md"))
            expected = dict(args, path="@output/" + facts["output_filename"])
            requests = []

            def serve(handler):
                handler.rfile.read(int(handler.headers["Content-Length"]))
                requests.append(handler.path)
                handler.send_response(200)
                handler.send_header("Content-Type", "text/event-stream")
                handler.end_headers()
                for record in records:
                    handler.wfile.write(b"data: " + budget_guard.encode(record) + b"\n\n")
                handler.wfile.write(b"data: [DONE]\n\n")

            # Both names alone are valid aliases. A changed name on the wire
            # must still fail before they can collapse to one canonical path.
            for mismatch in (None, "delta", "done", "item"):
                with self.subTest(mismatch=mismatch):
                    wire = changed if mismatch == "delta" else call["arguments"]
                    records = [
                        dict(type="response.output_item.added", item=dict(call, arguments="")),
                        dict(type="response.function_call_arguments.delta", item_id="item", delta=wire[:13]),
                        dict(type="response.function_call_arguments.delta", item_id="item", delta=wire[13:]),
                        dict(type="response.function_call_arguments.done", item_id="item",
                             arguments=changed if mismatch == "done" else call["arguments"]),
                        dict(type="response.output_item.done", item=dict(call, arguments=changed)
                             if mismatch == "item" else call),
                        dict(type="response.completed", response={"status":"completed", "output":[call],
                             "usage":{"input_tokens":86368, "output_tokens":10804}})]
                    requests.clear()
                    with patch.object(Backend, "do_POST", serve):
                        client = http.client.HTTPConnection(h.endpoint.hostname, h.endpoint.port, timeout=5)
                        try:
                            client.request("POST","/v1/responses",budget_guard.encode(req),{"thread-id":"small"})
                            response = client.getresponse()
                            body = response.read()
                        finally:
                            client.close()
                    self.assertEqual(requests, ["/v1/responses"])
                    if mismatch:
                        self.assertEqual(response.status, 400, body)
                        self.assertNotIn(b"function_call", body)
                        continue
                    self.assertEqual(response.status, 200, body)
                    events = [json.loads(line[5:]) for line in body.splitlines()
                              if line.startswith(b"data:") and line[5:].strip() != b"[DONE]"]
                    item, = [e["item"] for e in events if e["type"] == "response.output_item.done"]
                    self.assertEqual(item["call_id"], call["call_id"])
                    self.assertEqual(json.loads(item["arguments"]), expected)
                    self.assertEqual(events[-1]["response"]["output"], [item])
                    self.assertEqual(events[-1]["response"]["usage"], records[-1]["response"]["usage"])
                    deltas = "".join(e["delta"] for e in events if e["type"] == "response.function_call_arguments.delta")
                    self.assertEqual(json.loads(deltas), expected)
                    done, = [e for e in events if e["type"] == "response.function_call_arguments.done"]
                    self.assertEqual(json.loads(done["arguments"]), expected)

    def test_path_only_delivery_no_provider_calls(self):
        import hashlib
        from ContextProjectionTests import WRITER, pair, user
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH) as h:
            data = json.loads(h.policy.read_bytes())
            facts = data["agents"]["component"]["pinnedContext"]
            facts.update(WRITER, task_id="fixture", output_path_only=True, agent_id="component",
                         session_id="component", agent_role="component_lead", output_filename="audit.html")
            h.policy.write_bytes(budget_guard.encode(data))
            tools = [{"type":"function","name":"create_file"}]
            name = "@output/audit.html"
            path = "D:\\exports\\audit.html"
            content = "<html>ok</html>"
            version = hashlib.sha256(content.encode()).hexdigest()
            first = pair("c1","create_file",dict(path=name,content="<html>",part=1,final=False),
                         dict(ok=True,path=name,part=1,staged=True,next_part=2))
            last = pair("c2","create_file",dict(path=name,content="ok</html>",part=2,final=True),
                        dict(ok=True,path=name,output_path=path,status="added",version=version))
            req = dict(model=FLASH, tools=tools, input=[user("只回复路径","active"), *first, *last])
            status, body = h.request(req)
            self.assertEqual(status, 200)
            self.assertFalse(h.records)
            self.assertEqual(body["output"][0]["content"][0]["text"], chr(96)+path+chr(96))
            import http.client
            req["stream"] = True
            client = http.client.HTTPConnection(h.endpoint.hostname, h.endpoint.port, timeout=5)
            try:
                client.request("POST", "/v1/responses", budget_guard.encode(req), {"thread-id":"small"})
                stream = client.getresponse()
                self.assertEqual(stream.status, 200)
                body = stream.read()
            finally:
                client.close()
            self.assertFalse(h.records)
            self.assertIn("response.output_text.delta", str(body))
            self.assertIn("response.completed", str(body))
            for wrong in ({"output_directory":"D:/another"}, {"output_filename":"bad.md"},
                          {"output_path_only":False}, {"output_draft":{"next_part":2}}):
                self.assertIsNone(budget_guard.projection.confirmed_path(req, {**facts, **wrong}))
            first[0]["arguments"] = first[0]["arguments"].replace("html", "lost")
            self.assertIsNone(budget_guard.projection.confirmed_path(req, facts))

    def test_parent_pipe_limits_are_immutable(self):
        with harness(MODULE / "budget_guard.py", self.root, model=FLASH) as h:
            spec = dict(base_url=h.origin, model=FLASH, context_window=1048576, api_key="",
                        max_output_tokens=0, output_budget_tokens=0, task_budget_fen=10,
                        daily_budget_fen=40, retry_limit=0)
            frame = {"op":"routes","routes":{"actor":spec}}
            h.routes.replace(frame)
            self.assertEqual(h.routes.routes["actor"].limits, (10,40,0))
            spec["retry_limit"] = 2
            with self.assertRaises(ValueError):
                h.routes.replace(frame)


class FamilyUsageTests(unittest.TestCase):
    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.h = h = stack.enter_context(harness(MODULE / "budget_guard.py", self.root, model=FLASH,
                                                 window=1048576, target=0))
        self.policy = json.loads(h.policy.read_bytes())
        self.agents = self.policy["agents"]
        self.parent = self.agents["component"]
        self.parent.update(reviewerModel=FLASH, reviewBinding="review")
        self.parent["pinnedContext"]["task_id"] = "task-1"
        h.routes.default.limits = (1500, 0, -1)
        h.response_body["usage"] = dict(input_tokens=200, output_tokens=8, input_tokens_details=dict(cached_tokens=0))
        self.payload = dict(model=FLASH, input=[{"role":"user", "content":"synthetic request"}])

    def published(self,target):
        route = self.h.routes.default
        window = min(route.context_window, target or route.context_window)
        cap = route.max_output_tokens or (16384 if window >= 65536 else 4096)
        return dict(window=window, reserve=min(window//4,cap,route.output_budget_tokens or cap),margin=8)

    def review(self, target=0, owner="component", **changes):
        actor = "guardian/" + owner
        parent = self.agents[owner]
        facts = dict(parent["pinnedContext"], agent_id=actor, agent_role="guardian")
        self.agents[actor] = dict(role="guardian", parentAgent=owner, project="fixture",
                                  target=target,budgetPolicy=self.published(target), pinnedContext=facts)
        self.h.policy.write_bytes(encode(self.policy))
        headers = {"x-codex-parent-thread-id":parent["thread"], "x-openai-subagent":"guardian"}
        payload = dict(self.payload, client_metadata=dict(headers, thread_id="review-thread"), **changes)
        return request(self.h.endpoint, payload, "review-thread", {**headers, "session-id":parent["thread"]})

    def delegate(self, target, task="task-1"):
        facts = dict(self.parent["pinnedContext"], agent_id="worker", agent_role="read")
        facts.pop("task_id", None)
        self.agents["worker"] = dict(role="read", thread="child", parentAgent="component", project="fixture",
                                    target=target,budgetPolicy=self.published(target), pinnedContext=facts, billingTask=task,
                                    reviewerModel=FLASH, reviewBinding="child-review")
        self.h.policy.write_bytes(encode(self.policy))

    def events(self, kind):
        return [e for e in self.h.events if e["kind"] == kind]

    def test_automatic_review_is_counted_before_reserving(self):
        for target, effective in ((0,1048576), (32768,32768)):
            status, body = self.review(target)
            self.assertEqual(status, 200, body)
            check = self.events("checked")[-1]
            self.assertGreater(check["input"], 0)
            self.assertEqual(check["effective"], effective)
            self.assertEqual(check["reserve"], self.h.records[-1]["body"]["max_output_tokens"])
            self.assertEqual(check["inputLimit"], effective - check["reserve"] - 8)
        self.h.routes.default.limits = (0, 0, -1)
        self.assertEqual(self.review()[0], 200)
        self.assertGreater(self.events("checked")[-1]["input"], 0)

    def test_no_generation_on_insufficient_task_or_daily_budget_or_unmeasurable_history(self):
        for limits, reason in (((1,0,-1),"任务预算"), ((0,1,-1),"今日预算")):
            self.h.routes.default.limits = limits
            status, body = self.review()
            self.assertEqual(status, 400)
            self.assertIn(reason, body["error"]["message"])
            self.assertTrue(self.events("checked")[-1]["rejected"])
        self.h.routes.default.limits = (1500,0,-1)
        self.assertEqual(self.review(previous_response_id="external")[0], 400)
        self.assertFalse(self.h.records)
        self.assertFalse(self.events("task_usage"))

    def test_parent_compaction_delegate_and_reviews_share_a_single_task(self):
        self.delegate(8192)
        self.assertEqual(self.h.request(self.payload)[0], 200)
        metadata = {"x-codex-turn-metadata":json.dumps({"request_kind":"compaction"})}
        self.assertEqual(self.h.request(dict(self.payload, client_metadata=metadata))[0], 200)
        self.assertEqual(request(self.h.endpoint, self.payload, "child")[0], 200)
        self.assertEqual(self.review(owner="worker")[0], 200)
        self.assertEqual(self.review()[0], 200)
        self.assertEqual([e["agent"] for e in self.events("usage")],
                         ["component","component","worker","guardian/worker","guardian/component"])
        check = self.events("checked")[2]
        self.assertEqual((check["effective"],check["reserve"],check["inputLimit"]), (8192,2048,6136))
        totals = self.events("task_usage")
        self.assertEqual([(e["agent"], e["bindingTask"], e["task_usage"]["requests"]) for e in totals],
                         [("component","task-1",n) for n in range(1,6)])
        self.assertEqual(totals[-1]["task_usage"]["input"], 1000)
        self.assertNotIn("task-1", str(self.h.records))
        self.parent["pinnedContext"]["task_id"] = "next-task"
        self.h.policy.write_bytes(encode(self.policy))
        self.assertEqual(request(self.h.endpoint, self.payload, "child")[0], 409)
        self.assertEqual(self.review(owner="worker")[0], 409)
        self.assertEqual(self.review()[0], 200)
        self.assertEqual(self.events("task_usage")[-1]["task_usage"]["requests"], 1)

    def test_review_inherits_billing_not_the_parent_workflow(self):
        context = self.parent["pinnedContext"]
        context.pop("task_id")
        context["session_work"] = {"id":"private-work-id", "number":9}
        self.assertEqual(self.review()[0], 200)
        self.assertEqual(self.events("task_usage")[-1]["bindingTask"], "work:private-work-id:9")
        context["session_work"]["number"] = 10
        self.assertEqual(self.review()[0], 200)
        self.assertEqual(self.events("task_usage")[-1]["task_usage"]["requests"], 1)
        del context["session_work"]
        context.update(billing_ticket=12, isolated_work_order=True, isolated_executor=True,
                       ticket_call_policy=ticket_call_policy())
        self.assertEqual(self.review()[0], 200)
        snapshot = self.events("task_usage")[-1]
        self.assertEqual((snapshot["agent"], snapshot["bindingTask"], snapshot["task_usage"]["requests"]),
                         ("component", "ticket:12", 1))
        for row in self.h.records:
            facts = read_facts(row["body"]["input"][0])
            self.assertFalse(set(facts) & {"billing_ticket","session_work","isolated_work_order","isolated_executor",
                                           "ticket_call_policy"})

    def test_ticket_scope_is_shared_only_inside_the_bound_session(self):
        self.parent["pinnedContext"].pop("task_id")
        self.parent["pinnedContext"].update(billing_ticket=17, isolated_work_order=True)
        self.delegate(8192)
        worker = self.agents["worker"]
        for key in ("billing_ticket", "isolated_work_order"):
            worker["pinnedContext"].pop(key)
        worker.pop("billingTask")
        worker["billingTicket"] = 17
        self.assertEqual(self.review()[0], 200)
        self.assertEqual(request(self.h.endpoint, self.payload, "child")[0], 200)
        self.assertEqual(self.review(owner="worker")[0], 200)
        self.assertEqual(self.events("task_usage")[-1]["task_usage"]["requests"], 3)
        self.agents["other"] = dict(self.parent, thread="other-thread",
            pinnedContext=dict(self.parent["pinnedContext"], agent_id="other", session_id="other"))
        self.assertEqual(self.review(owner="other")[0], 200)
        snapshots = self.events("task_usage")
        self.assertEqual(snapshots[-1]["agent"], "other")
        self.assertEqual(snapshots[-1]["task_usage"]["requests"], 1)
        self.assertEqual({e["bindingTask"] for e in snapshots}, {"ticket:17"})

    @patch("time.time", return_value=OFF)
    def test_missing_review_receipt_holds_the_parent_budget(self, _):
        self.h.routes.default.limits = (10,0,-1)
        del self.h.response_body["usage"]
        self.assertEqual(self.review()[0], 200)
        self.assertEqual(self.events("task_usage")[-1]["task_usage"]["unknown_requests"], 1)
        status, response = self.h.request(self.payload)
        self.assertEqual(status, 400)
        self.assertIn("任务预算", response["error"]["message"])
        self.assertEqual(len(self.h.records), 1)

    @patch("time.time", return_value=OFF)
    def test_parallel_worker_cannot_spend_a_pending_parent_reservation(self, _):
        self.policy["executionPolicy"] = {"version":1, "mode":"parallel"}
        self.delegate(0)
        self.h.routes.default.limits = (10,0,-1)
        started, finish = Event(), Event()
        completed = self.h.response_body
        def hold(payload):
            started.set()
            finish.wait(4)
            return completed
        self.h.response_body = hold
        with ThreadPoolExecutor(max_workers=1) as pool:
            parent = pool.submit(self.h.request, self.payload)
            try:
                self.assertTrue(started.wait(2))
                status, response = request(self.h.endpoint, self.payload, "child")
                self.assertFalse(parent.done(), "Worker was checked only after the parent reservation ended")
                self.assertEqual(status, 400)
                self.assertIn("任务预算", response["error"]["message"])
            finally:
                finish.set()
            self.assertEqual(parent.result(timeout=5)[0], 200)
        self.assertEqual(len(self.h.records), 1)

    def test_window_and_output_caps_use_the_current_route(self):
        endpoint = self.h.routes.default
        endpoint.max_output_tokens, endpoint.output_budget_tokens = 12000, 6000
        for window, requested, reserve in ((131072,9000,6000), (8192,9000,2048), (1048576,3000,3000)):
            endpoint.context_window = window
            self.assertEqual(self.review(max_output_tokens=requested)[0], 200)
            check = self.events("checked")[-1]
            self.assertEqual((check["capacity"], check["effective"], check["reserve"]),
                             (window, window, reserve))
            self.assertEqual(self.h.records[-1]["body"]["max_output_tokens"], reserve)

    def test_exact_count_uses_the_same_boundary_for_all_windows(self):
        endpoint = self.h.routes.default
        for window, reserve in ((8192,2048), (131072,16384), (1048576,16384)):
            endpoint.context_window = window
            available = window - reserve - 8
            with patch.object(endpoint.counter, "count", side_effect=[available, available + 1]):
                self.assertEqual(self.review()[0], 200)
                sent = len(self.h.records)
                status, error = self.review()
                self.assertEqual(status, 400)
                self.assertEqual(error["error"]["code"], "context_length_exceeded")
                self.assertEqual(len(self.h.records), sent)
                self.assertEqual(self.events("checked")[-1]["inputLimit"], available)


if __name__ == "__main__":
    unittest.main()
