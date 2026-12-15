"""Exercise recovery through the real relay with a metered, loopback-only model."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest

from BudgetRelayTests import agent_facts, encode, request as post
from ContextProjectionTests import MAP, MCP, request, user
from DeepSeekFineCountTests import harness


GUARD = Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule" / "budget_guard.py"
sys.path.insert(0, str(GUARD.parent))
import budget_guard


FLASH = "deepseek-flash"
HINT = "Use JSON integer part and boolean final"
PRIVATE = "private-rejected-content"


def section(part, final, content="new section"):
    return dict(type="function_call", name="create_file", namespace=MCP, call_id="write",
                arguments=json.dumps(dict(part=part, final=final, content=content)))


def reply(item):
    return dict(status="completed", output=[item],
                usage=dict(input_tokens=500, output_tokens=80, input_tokens_details=dict(cached_tokens=50)))


def model_request(tools=True, stream=False):
    payload = request([user("private-prompt", "live")])
    payload.update(model=FLASH, stream=stream)
    if tools:
        payload["tools"] = [dict(type="namespace", name=MCP, tools=[dict(type="function", name="create_file")])]
    return payload


def bind(h, task, *, project="fixture", thread="small", document=True, **changes):
    policy = json.loads(h.policy.read_bytes())
    facts = {**agent_facts("component", project), **(MAP if document else {})}
    facts.update(agent_id="component", session_id="component", agent_role="component_lead",
                 task_id=task, **changes)
    policy["agents"]["component"].update(thread=thread, project=project, pinnedContext=facts)
    policy["projectSessions"] = {project: [{"id": "component"}]}
    h.policy.write_bytes(encode(policy))


class RecoveryRelayTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.memory = self.root / "recovery-memory.json"
        self.journal = self.root / "provider-usage.jsonl"

    def relay(self, model=FLASH, assigned=None):
        return harness(GUARD, self.root, model=model, window=1048576, target=0, assigned=assigned)

    def check_section_counts(self, format_passed, failures=1):
        entry, = json.loads(self.memory.read_bytes())["entries"]
        self.assertEqual((entry["code"], entry["failures"], entry["format_passed"]), ("section_fields", failures, format_passed))

    def check_hint(self, sent):
        self.assertNotIn(HINT, sent["instructions"])
        self.assertEqual(sent["input"][-1]["role"], "developer")
        self.assertIn(HINT, str(sent["input"][-1]["content"]))

    def exchange(self, h, call=None, *, status=200, thread="small", capped=False, tools=True):
        payload = model_request(tools, capped)
        message = dict(type="message", role="assistant", content=[dict(type="output_text", text="ok")])
        h.response_body = reply(call or message)
        if capped:
            h.response_body.update(status="incomplete", incomplete_details={"reason": "max_output_tokens"})
        before = len(self.journal.read_bytes().splitlines()) if self.journal.exists() else 0
        start, event_start = len(h.records), len(h.events)
        code, response = post(h.endpoint, payload, thread)
        self.assertEqual(code, status, response)
        self.assertNotIn(PRIVATE, str(response))
        sent, = [row["body"] for row in h.records[start:] if row["path"].endswith("/responses")]
        events = h.events[event_start:]
        usage, = [e["task_usage"] for e in events if e["kind"] == "task_usage"]
        self.assertEqual((usage["requests"], usage["retries"]), (1, 0))
        self.assertGreater(usage["cost_nano_cny"], 0)
        rows = self.journal.read_bytes().splitlines()
        self.assertEqual(len(rows), before + 1)
        self.assertFalse(json.loads(rows[-1])["retry"])
        recovery = [(e["action"], e["reason"]) for e in events if e["kind"] == "recovery"]
        self.assertNotIn(PRIVATE, str(events) + str(sent))
        return sent, response, recovery

    def test_rejected_section_guides_a_new_task_and_survives_restart(self):
        with self.relay() as h:
            bind(h, "first-private-task", output_filename="private-original.html")
            sent, _, events = self.exchange(h, section("1", False, PRIVATE), status=400)
            self.assertNotIn(HINT, str(sent))
            original = sent
            self.assertIn(("rejected", "section_fields"), events)
            self.assertNotIn(("format_passed", "section_fields"), events)
            self.check_section_counts(0)

            # Plain text can be valid terminal output, but does not exercise the rejected fields.
            bind(h, "text-only")
            sent, _, events = self.exchange(h)
            self.check_hint(sent)
            self.assertEqual(sent["instructions"], original["instructions"])
            self.assertNotIn(("format_passed", "section_fields"), events)
            self.check_section_counts(0)

            draft = dict(path="@output/next.html", next_part=4, tail="old text")
            bind(h, "different-task", thread="new", output_filename="next.html", output_draft=draft)
            sent, response, events = self.exchange(h, section(4, True), thread="new")
            self.check_hint(sent)
            schema = sent["tools"][0]["tools"][0]["parameters"]
            self.assertEqual(schema["properties"]["part"]["enum"], [4])
            self.assertNotIn("path", schema["properties"])
            args = json.loads(response["output"][0]["arguments"])
            self.assertEqual(args["path"], draft["path"])
            self.assertIn(("applied", "section_fields"), events)
            self.assertIn(("format_passed", "section_fields"), events)
            self.check_section_counts(1)

        # harness reloads the handler module and starts a fresh HTTP server over the same state directory.
        with self.relay() as h:
            draft = dict(path="@output/restored.html", next_part=5, tail="latest text")
            bind(h, "after-restart", output_filename="restored.html", output_draft=draft)
            sent, _, events = self.exchange(h, section(5, True))
            self.check_hint(sent)
            self.assertEqual(sent["tools"], original["tools"])
            self.assertIn(("applied", "section_fields"), events)
            self.assertNotIn("private-original.html", str(sent))
            self.assertNotIn("next.html", str(sent))
            self.assertNotIn(("format_passed", "section_fields"), events)
            self.check_section_counts(1)
            memory = self.memory.read_text(encoding="utf-8")
            for text in (PRIVATE, "private-prompt", "private-original.html", "first-private-task", "fixture", h.api_key):
                self.assertNotIn(text, memory)

    def test_wrong_part_is_rejected_before_and_after_a_format_passed_recovery(self):
        with self.relay() as h:
            bind(h, "initial")
            self.exchange(h, section(1, 1, PRIVATE), status=400)
            draft = dict(path="@output/restored.html", next_part=4, tail="old text")
            for format_passed in (False, True):
                if format_passed:
                    bind(h, "corrected", output_filename="restored.html", output_draft=draft)
                    self.exchange(h, section(4, True))
                    self.check_section_counts(1, failures=2)
                bind(h, "wrong-" + str(format_passed), output_filename="restored.html", output_draft=draft)
                sent, response, events = self.exchange(h, section(2, True, PRIVATE), status=400)
                self.assertIn("第 3 段已确认", response["error"]["message"])
                self.assertIn("继续", response["error"]["message"])
                part = sent["tools"][0]["tools"][0]["parameters"]["properties"]["part"]
                self.assertEqual(part.get("enum"), None if format_passed else [4])
                self.assertIn(("rejected", "section_fields"), events)
                self.assertNotIn(("format_passed", "section_fields"), events)
                self.check_section_counts(0, failures=3 if format_passed else 2)

    def test_unsupported_write_mode_never_enables_sections(self):
        with self.relay() as h:
            # A current complete-file turn must not inherit a previous export's
            # protocol, even when writing to the output directory is allowed.
            def complete_file(task):
                bind(h,task,output_parts=False,output_parts_required=False,output_host_bound=False,
                     output_filename="new.md")
            complete_file("old-protocol")
            call = section(1,False)
            call["arguments"] = json.dumps(dict(path="@output/new.md",part=1,final=False,content=PRIVATE))
            _, _, events = self.exchange(h,call,status=400)
            self.assertIn(("rejected","write_mode"),events)
            complete_file("next")
            call["arguments"] = json.dumps(dict(path="@output/new.md",content="ok"))
            sent, _, events = self.exchange(h,call)
            params = sent["tools"][0]["tools"][0]["parameters"]
            self.assertNotIn("part",params["properties"])
            self.assertNotIn("final",params["properties"])
            self.assertIn(("applied","write_mode"),events)
            self.assertIn(("format_passed","write_mode"),events)
            bind(h,"new-document")
            _, _, events = self.exchange(h,section(1,True))
            self.assertNotIn(("applied","write_mode"),events)

    def test_direct_development_uses_its_own_current_menu(self):
        self.root = self.root / "budget"
        self.root.mkdir()
        with self.relay() as h:
            work = self.root.parent / "session-work"
            work.mkdir()
            binding = dict(number=1, id="10203040-5060-7080-9000-001122334455")
            bind(h, "task", document=False, session_work=binding)
            state = dict(binding,version=1,project="fixture",actor="component",thread="small",
                         workflowSummary=dict(mode="explore",stage="explore",denied_tools=[],actions=[]))
            (work / (binding["id"]+".json")).write_bytes(encode(state))
            payload = model_request()
            payload["instructions"] = "fixture"
            payload["tools"][0]["tools"].append({"type":"function","name":"ticket_get_changes"})
            h.response_body = reply(section(1,False,PRIVATE))
            status, _ = h.request(payload)
            self.assertEqual(status,400)
            h.response_body = reply(dict(type="function_call",name="ticket_get_changes",namespace=MCP,
                                         call_id="check",arguments="{}"))
            status, _ = h.request(payload)
            self.assertEqual(status,200)
            self.assertNotIn("create_file",str(h.records[-1]["body"]["tools"]))
            self.assertEqual([e["action"] for e in h.events if e["kind"]=="recovery"],
                             ["rejected","applied"])
            self.assertFalse((self.root / "verified-lessons.json").exists())
            self.assertEqual(len([r for r in h.records if r["path"].endswith("/responses")]),2)

    def test_only_the_current_authorized_scope_receives_the_rule(self):
        with self.relay() as h:
            bind(h, "initial")
            _, _, events = self.exchange(h, section(1, 1, PRIVATE), status=400)
            self.assertIn(("rejected", "section_fields"), events)
            bind(h, "unrelated", project="fixture-other")
            sent, _, events = self.exchange(h, section(1, True))
            self.assertNotIn(HINT, str(sent))
            self.assertNotIn(("applied", "section_fields"), events)
            bind(h, "chat", document=False)
            sent, _, events = self.exchange(h, tools=False)
            self.assertNotIn(HINT, str(sent))
            self.assertFalse(events)
            bind(h, "unbound", output_host_bound=False)
            sent, _, events = self.exchange(h)
            self.assertNotIn(HINT, str(sent))
            self.assertNotIn(("applied", "section_fields"), events)
            bind(h, "revoked", output_writable=False)
            sent, _, events = self.exchange(h, section(1, True, PRIVATE), status=400)
            self.assertNotIn(HINT, str(sent))
            self.assertNotIn("create_file", str(sent["tools"]))
            self.assertFalse([e for e in events if e[1] == "section_fields"])

        with self.relay(model="deepseek-v4-pro") as h:
            bind(h, "other-model")
            sent, _, events = self.exchange(h, section(1, True))
            self.assertEqual(sent["model"], "deepseek-v4-pro")
            self.assertNotIn(HINT, str(sent))
            self.assertNotIn(("applied", "section_fields"), events)

    def test_local_refusals_cannot_teach_a_model_failure_or_charge(self):
        with self.relay() as h:
            bind(h, "invalid-grant", output_draft=dict(path="@output/different.html", next_part=2))
            status, response = h.request(model_request())
            self.assertEqual(status, 400, response)
            self.assertIn("草稿", str(response))
            bind(h, "no-budget")
            h.routes.default.limits = (1, 0, -1)
            status, response = h.request(model_request())
            self.assertEqual(status, 400, response)
            self.assertIn("任务预算", str(response))
            self.assertFalse([r for r in h.records if r["path"].endswith("/responses")])
            self.assertFalse([e for e in h.events if e["kind"] in ("recovery", "task_usage")])
            self.assertFalse(self.journal.exists())
            self.assertFalse(self.memory.exists())

    def test_incomplete_stream_does_not_release_or_retry_the_partial_tool(self):
        with self.relay() as h:
            bind(h, "capped")
            partial = dict(section(1, False), status="incomplete", arguments='{"content":"' + PRIVATE)
            _, error, events = self.exchange(h, partial, status=400, capped=True)
            self.assertEqual(error["error"]["code"], "max_output_tokens")
            self.assertIn(("rejected", "output_limit"), events)
            self.assertNotIn(("rejected", "section_fields"), events)
            bind(h, "next")
            _, _, events = self.exchange(h, section(1, True))
            self.assertIn(("applied", "output_limit"), events)

    def test_retry_refreshes_ticket_evidence_without_replacing_the_trailing_hint(self):
        context = {"work_state": {"ticket": {"number": 6}, "reads": []}}
        frame = dict(role="user", content=[])
        items = [frame, dict(type="function_call", call_id="get", name="ticket_get_changes", arguments="{}"),
                 dict(type="function_call_output", call_id="get", output="ok")]
        part = budget_guard.split_work_state(items, frame, context)
        self.assertIsNotNone(part)
        # A previous failure can append advice after the receipt before a new read needs correction.
        hint = dict(type="message", role="developer", content="previous recovery")
        items.append(hint)
        handler = SimpleNamespace(runtime_context=context, work_part=part)
        reads = [{"requested_range": [1, 3]}]
        updated = budget_guard.Handler.recovered_input(handler, items, reads)
        self.assertEqual(updated[-1], hint)
        self.assertEqual(updated[-2]["output"][:-1], items[-2]["output"][:-1])
        self.assertEqual(updated[-2]["output"][-1], budget_guard.runtime_part({"work_state": {"reads": reads}}))
        self.assertIs(items[-2]["output"][-1], part)

    def test_ticket_allows_one_correction_then_stops_a_known_invalid_selection(self):
        with self.relay(assigned="execute") as h:
            payload = request([dict(type="compaction", encrypted_content="restored")])
            tool = dict(type="function", name="ticket_get_changes")
            payload.update(model=FLASH, tools=[dict(type="namespace", name=MCP, tools=[tool])])
            good = dict(type="function_call", name=tool["name"], namespace=MCP, call_id="corrected", arguments="{}")
            bad = dict(good, name="not_published", call_id="bad", arguments=json.dumps({"reason": PRIVATE}))
            planned = iter([bad, good])
            h.response_body = lambda _: reply(next(planned, bad))
            code, response = h.request(payload)
            self.assertEqual(code, 200, response)
            self.assertEqual(response["output"], [good])
            self.assertEqual(len([r for r in h.records if r["path"].endswith("/responses")]), 2)
            # A different operation is not verification of the rejected one.
            self.assertEqual([e["action"] for e in h.events if e["kind"] == "recovery"
                              and e["reason"] == "tool_unavailable"], ["rejected", "applied"])
            self.assertFalse((self.root / "verified-lessons.json").exists())

            start = len(h.events)
            payload["input"].extend([good, dict(type="function_call_output", call_id=good["call_id"], output="ok")])
            code, response = h.request(payload)
            self.assertEqual(code, 400, response)
            sent = [r["body"] for r in h.records if r["path"].endswith("/responses")]
            self.assertEqual(len(sent), 3)
            self.assertEqual(response["error"]["code"], "tool_unavailable")
            self.assertEqual(sent[2]["tools"], sent[0]["tools"])
            self.assertEqual(sent[2]["instructions"], sent[0]["instructions"])
            self.assertEqual(sent[2]["input"][-1]["role"], "developer")
            self.assertNotIn(PRIVATE, str(sent) + str(h.events) + str(response))
            reasons = [e["action"] for e in h.events[start:]
                       if e["kind"] == "recovery" and e["reason"] == "tool_unavailable"]
            self.assertIn("applied", reasons)
            self.assertIn("stopped", reasons)
            rows = [json.loads(row) for row in self.journal.read_bytes().splitlines()]
            self.assertEqual([row["retry"] for row in rows], [False, True, False])
            usage = [e["task_usage"] for e in h.events if e["kind"] == "task_usage"]
            self.assertEqual([(u["requests"], u["retries"]) for u in usage], [(1, 0), (2, 1), (3, 1)])


if __name__ == "__main__":
    unittest.main()
