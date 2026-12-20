"""Exercise recovery through the real relay with a metered, loopback-only model."""
import json
from contextlib import closing
from pathlib import Path
import sqlite3
import ssl
import sys
from tempfile import TemporaryDirectory
import unittest

from BudgetRelayTests import workflow_summary, agent_facts, encode, request as post
from ContextProjectionTests import MAP, request, user
from DeepSeekFineCountTests import harness


GUARD = Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule" / "budget_guard.py"
sys.path.insert(0, str(GUARD.parent))


FLASH = "deepseek-flash"
HINT = "Use JSON integer part and boolean final"
PRIVATE = "private-rejected-content"


def section(part, final, content="new section"):
    return dict(type="function_call", name="create_file", call_id="write",
                arguments=json.dumps(dict(part=part, final=final, content=content)))


def reply(item):
    return dict(status="completed", output=[item],
                usage=dict(input_tokens=500, output_tokens=80, input_tokens_details=dict(cached_tokens=50)))


def model_request(tools=True, stream=False):
    payload = request([user("private-prompt", "live")])
    payload.update(model=FLASH, stream=stream)
    if tools:
        payload["tools"] = [dict(type="function", name="create_file")]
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

    def transport(self, h, *, failures=0, lost_reply=False, cut_body=False, fault=ssl.SSLEOFError):
        bind(h, "transport", document=False)
        calls = []
        def configure(connection):
            connect, receive = connection.connect, connection.getresponse
            def handshake():
                calls.append("connect")
                if len(calls) <= failures:
                    raise fault(8, PRIVATE)
                connect()

            def response():
                reply = receive()
                if lost_reply:
                    reply.close()
                    raise ssl.SSLEOFError(8, PRIVATE)
                if cut_body:
                    read = reply.read
                    def interrupted(*_args, **_kwargs):
                        self.assertTrue(read(1))
                        reply.close()
                        raise ConnectionResetError(8, PRIVATE)
                    reply.read = interrupted
                return reply
            connection.connect, connection.getresponse = handshake, response
        h.configure_transport = configure
        return calls

    def check_transport(self, status, body, code, phase, delivery):
        self.assertEqual(status,502)
        outer = body["error"]
        self.assertEqual((outer["type"],outer["code"]),("server_error",code))
        inner = json.loads(outer["message"])
        self.assertEqual((inner["code"],inner["phase"],inner["delivery"]),(code,phase,delivery))
        self.assertTrue(inner["message"].strip())
        self.assertNotIn(PRIVATE,str(body))

    def test_paid_retry_limit_zero_then_one_across_restarts(self):
        for limit, attempts in ((0,1),(1,2),(1,1)):
            with self.subTest(limit=limit,attempts=attempts), self.relay() as h:
                h.routes.default.limits = (0,0,limit)
                calls = self.transport(h,failures=1,fault=ConnectionResetError)
                if attempts==2:
                    self.exchange(h,tools=False)
                else:
                    self.check_transport(*h.request(model_request(tools=False)),
                                         "upstream_connect_failed","connect","not_sent")
                    self.assertFalse(h.records)
                self.assertEqual(len(calls),attempts)
        self.assertEqual(len(self.journal.read_bytes().splitlines()),1)

    def test_paid_handshake_before_send_reconnects_once(self):
        with self.relay() as h:
            calls = self.transport(h, failures=1)
            self.exchange(h, tools=False)
            self.assertEqual(len(calls), 2)
            row, = map(json.loads, self.journal.read_bytes().splitlines())
            self.assertEqual((row["input"],row["output"]), (500,80))

    def test_paid_handshake_exhausted_is_not_charged(self):
        with self.relay() as h:
            calls = self.transport(h, failures=3)
            code, error = h.request(model_request(tools=False))
            self.check_transport(code,error,"upstream_connect_failed","connect","not_sent")
            self.assertEqual(len(calls), 2)
            self.assertNotIn(PRIVATE, str(error))
            self.assertFalse(h.records)
            self.assertFalse(self.journal.exists() and self.journal.stat().st_size)
            holds = self.journal.with_suffix(".jsonl.holds.sqlite3")
            self.assertTrue(holds.is_file())
            with closing(sqlite3.connect(holds)) as db:
                self.assertEqual(db.execute("SELECT COUNT(*) FROM holds").fetchone(), (0,))

    def test_paid_connection_lost_after_post_keeps_one_unknown_usage(self):
        with self.relay() as h:
            calls = self.transport(h, lost_reply=True)
            code, error = h.request(model_request(tools=False))
            self.check_transport(code,error,"upstream_delivery_unknown","delivery","unknown")
            self.assertEqual((len(calls),len(h.records)),(1,1))
            self.assertEqual(h.records[0]["path"],"/v1/responses")
            row, = map(json.loads, self.journal.read_bytes().splitlines())
            self.assertEqual((row["retry"],row["input"],row["output"]), (False,None,None))
            usage, = [e["task_usage"] for e in h.events if e.get("kind")=="task_usage"]
            self.assertEqual((usage["requests"],usage["retries"],usage["unknown_requests"]), (1,0,1))

    def test_certificate_failure_is_not_retried(self):
        with self.relay() as h:
            calls = self.transport(h, failures=1,fault=ssl.SSLCertVerificationError)
            self.check_transport(*h.request(model_request(tools=False)),
                                 "upstream_connect_failed","connect","not_sent")
            self.assertEqual(len(calls),1)
            self.assertFalse(h.records)
            self.assertFalse(self.journal.exists() and self.journal.stat().st_size)

    def test_paid_interrupted_body_is_not_replayed_or_called_unsent(self):
        with self.relay() as h:
            calls = self.transport(h,cut_body=True)
            self.check_transport(*h.request(model_request(tools=False)),
                                 "incomplete_response","response","response_started")
            self.assertEqual((len(calls),len(h.records)),(1,1))
            row, = map(json.loads,self.journal.read_bytes().splitlines())
            self.assertEqual((row["retry"],row["input"],row["output"]),(False,None,None))

    def test_provider_http_error_cannot_attest_request_was_unsent(self):
        with self.relay() as h:
            calls = self.transport(h)
            h.response_status = 502
            claim = dict(code="upstream_connect_failed", phase="connect", delivery="not_sent", message=PRIVATE)
            h.response_body = {"error":dict(type="server_error",code=claim["code"],message=json.dumps(claim))}
            status, body = h.request(model_request(tools=False))
            self.assertEqual((status,len(calls),len(h.records)),(502,1,1))
            self.assertNotIn(PRIVATE,str(body))
            self.assertNotIn("not_sent",str(body))
            self.assertTrue(body["error"]["message"])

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
        if status == 400 and not capped:
            denial, = [e for e in events if e["kind"]=="tool_validation"]
            actual, = [e for e in events if e["kind"]=="usage"]
            self.assertEqual((actual["input"],actual["output"],actual["requestId"]),
                             (500,80,denial["requestId"]))
            self.assertEqual((denial["correction"],denial["executed"],denial["rejectionReason"]),
                             ("blocked",False,"not_streaming"))
        rows = self.journal.read_bytes().splitlines()
        self.assertEqual(len(rows), before + 1)
        self.assertFalse(json.loads(rows[-1])["retry"])
        recovery = [(e["action"], e["reason"]) for e in events if e["kind"] == "recovery"]
        self.assertNotIn(PRIVATE, str(events) + str(sent))
        self.assertFalse(recovery, "validation is not execution evidence")
        self.assertFalse(self.memory.exists())
        self.assertFalse((self.root / "verified-lessons.json").exists())
        return sent, response, recovery

    def test_rejected_section_never_becomes_durable_advice(self):
        with self.relay() as h:
            bind(h, "first-private-task", output_filename="private-original.html")
            original, error, _ = self.exchange(h, section("1", False, PRIVATE), status=400)
            self.assertNotIn("output", error)
            self.assertIn("未发布",error["error"]["message"])
            self.assertNotIn(HINT, str(original))
        with self.relay() as h:
            bind(h, "independent", output_filename="private-original.html")
            sent, _, _ = self.exchange(h)
            self.assertEqual(sent["tools"], original["tools"])
            self.assertEqual(sent["instructions"], original["instructions"])
            self.assertNotIn(HINT, str(sent))
            self.assertFalse((self.root / "recovery-memory.json").exists())

    def test_wrong_part_is_rejected_even_after_valid_format(self):
        with self.relay() as h:
            draft = dict(path="@output/restored.html", next_part=4, tail="old text")
            for attempt in range(2):
                bind(h, "wrong-" + str(attempt), output_filename="restored.html", output_draft=draft)
                sent, response, _ = self.exchange(h, section(2, True, PRIVATE), status=400)
                self.assertIn("第 3 段已确认", response["error"]["message"])
                self.assertIn("继续", response["error"]["message"])
                self.assertNotIn("output",response)
                self.assertIn('"part":4', sent["input"][-1]["content"])
                bind(h, "new-" + str(attempt), output_filename="restored.html", output_draft=draft)
                current, success, _ = self.exchange(h, section(4, True))
                self.assertEqual(current["tools"], sent["tools"])
                self.assertEqual(json.loads(success["output"][0]["arguments"])["part"],4)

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
            self.assertFalse(events)
            complete_file("next")
            call["arguments"] = json.dumps(dict(path="@output/new.md",content="ok"))
            sent, _, events = self.exchange(h,call)
            params = sent["tools"][0]["parameters"]
            self.assertNotIn("part",params["properties"])
            self.assertNotIn("final",params["properties"])
            self.assertFalse(events)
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
                         workflowSummary=workflow_summary(1,"explore","explore",direct=True))
            (work / (binding["id"]+".json")).write_bytes(encode(state))
            payload = model_request()
            payload["instructions"] = "fixture"
            payload["tools"].append({"type":"function","name":"ticket_get_changes"})
            h.response_body = reply(section(1,False,PRIVATE))
            status, _ = h.request(payload)
            self.assertEqual(status,400)
            h.response_body = reply(dict(type="function_call",name="ticket_get_changes",
                                         call_id="check",arguments="{}"))
            status, _ = h.request(payload)
            self.assertEqual(status,200)
            self.assertNotIn("create_file",str(h.records[-1]["body"]["tools"]))
            self.assertFalse([e for e in h.events if e["kind"]=="recovery"])
            self.assertFalse((self.root / "verified-lessons.json").exists())
            self.assertEqual(len([r for r in h.records if r["path"].endswith("/responses")]),2)

    def test_no_protocol_rules_follow_an_unrelated_project_or_model(self):
        with self.relay() as h:
            bind(h,"initial")
            self.exchange(h,section(1,1,PRIVATE),status=400)
            bind(h,"other",project="another")
            sent,_,_=self.exchange(h,section(1,True))
            self.assertNotIn(HINT,str(sent))
            bind(h,"chat",document=False)
            sent,_,_=self.exchange(h,tools=False)
            self.assertNotIn(HINT,str(sent))
            self.assertFalse(sent.get("tools"))
        with self.relay(model="deepseek-v4-pro") as h:
            bind(h,"new-model")
            sent,_,_=self.exchange(h,section(1,True))
            self.assertEqual(sent["model"],"deepseek-v4-pro")
            self.assertNotIn(HINT,str(sent))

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
            self.assertEqual(self.journal.read_bytes(), b"")
            self.assertFalse(self.memory.exists())

    def test_incomplete_stream_does_not_release_or_retry_the_partial_tool(self):
        with self.relay() as h:
            bind(h, "capped")
            partial = dict(section(1, False), status="incomplete", arguments='{"content":"' + PRIVATE)
            _, error, events = self.exchange(h, partial, status=400, capped=True)
            self.assertEqual(error["error"]["code"], "max_output_tokens")
            self.assertNotIn("output",error)
            self.assertFalse(events)
            bind(h,"after-interruption")
            sent,_,_=self.exchange(h,section(1,True))
            self.assertNotIn(PRIVATE,str(sent))

    def test_ticket_invalid_json_does_not_consume_a_second_generation(self):
        with self.relay(assigned="execute") as h:
            payload = request([dict(type="compaction",encrypted_content="restored")])
            tool = dict(type="function", name="ticket_get_changes")
            payload.update(model=FLASH, tools=[tool])
            good = dict(type="function_call",name=tool["name"],call_id="ok",arguments="{}")
            bad = dict(good,name="not_published",call_id="bad",arguments=json.dumps({"reason":PRIVATE}))
            planned = iter([bad, good])
            h.response_body = lambda _:reply(next(planned))
            status,error = h.request(payload)
            self.assertEqual(status,400,error)
            self.assertEqual(error["error"]["code"],"tool_unavailable")
            self.assertNotIn("output",error)
            self.assertEqual(len([r for r in h.records if r["path"].endswith("/responses")]),1)
            self.assertNotIn(PRIVATE,str(error)+str(h.events))
            self.assertFalse(self.memory.exists())
            status,response = h.request(payload)
            self.assertEqual(status,200,response)
            self.assertEqual(response["output"],[good])
            self.assertEqual(len([r for r in h.records if r["path"].endswith("/responses")]),2)
            self.assertFalse([e for e in h.events if e["kind"]=="recovery"])

    def test_provider_context_window_failure_cannot_trigger_replay(self):
        with self.relay() as h:
            bind(h,"over-limit", document=False)
            payload=model_request(tools=False)
            payload["input"][-1]["content"]="x"*180000
            h.routes.default.context_window=4096
            h.response_body=reply(section(1,False,PRIVATE))
            code,error=h.request(payload)
            self.assertEqual(code,400,error)
            self.assertEqual(error["error"]["code"],"context_length_exceeded")
            self.assertFalse([r for r in h.records if r["path"].endswith("/responses")])
            self.assertFalse(self.journal.exists())


if __name__ == "__main__":
    unittest.main()
