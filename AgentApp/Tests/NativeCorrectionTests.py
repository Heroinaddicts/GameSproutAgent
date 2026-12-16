"""One native correction per authorized turn, using the real relay and an offline peer."""
from concurrent.futures import ThreadPoolExecutor
import http.client
from http.server import ThreadingHTTPServer
import hashlib
import json
from pathlib import Path
import tempfile
import threading
import unittest
from unittest.mock import patch

from CheckNativeToolRecovery import AGENT, ANSWER, CALL, LARGE, MODEL, Responses, encode, frames, packets
import budget_guard as guard


THREAD = "fixture-thread"
USER = {"role": "user", "content": "Check the sample"}
TOOL = {"type": "function", "name": "read_file"}
HEADER = guard.tool_rejection.HEADER


def request(turn="turn-1", items=None, **overrides):
    info = dict(thread_id=THREAD, turn_id=turn, request_kind="turn")
    meta = {"thread_id": THREAD, "turn_id": turn, "x-codex-turn-metadata": json.dumps(info)}
    return dict({"model": MODEL, "stream": True, "tools": [TOOL], "input": items or [USER],
                 "client_metadata": meta}, **overrides)


class Peer(Responses):
    def do_POST(self):
        self.server.requests.append(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.paths.append(self.path)
        self.server.forwarded_headers.extend(self.headers.get_all(HEADER, []))
        if self.path == "/v1/responses/input_tokens":
            return self.reply(encode({"input_tokens": 300}))
        if self.path != "/v1/responses":
            return self.send_error(404)
        self.reply(self.server.wire or packets(*frames(self.server.item)), self.server.media)


class RelayFixture(unittest.TestCase):
    def listen(self, handler):
        server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        worker = threading.Thread(target=server.serve_forever, args=(.02,), daemon=True)
        worker.start()
        self.addCleanup(server.server_close)
        self.addCleanup(worker.join)
        self.addCleanup(server.shutdown)
        return server

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name).resolve()
        self.peer = self.listen(Peer)
        self.peer.paths = []
        self.peer.forwarded_headers = []
        self.addCleanup(lambda:self.assertEqual(self.peer.forwarded_headers, []))
        self.responses = threading.local()
        self.peer.requests = []
        self.peer.wire = None
        self.peer.media = "text/event-stream"
        self.peer.item = CALL
        self.assertNotIn(self.peer.server_port, (8081, 8082))
        self.relay = self.listen(guard.Handler)
        self.relay.route = "/guard"
        self.relay.policy = root / "budget/sessions.json"
        self.relay.policy.parent.mkdir()
        self.relay.model_routes = guard.ModelRoutes(None, MODEL, LARGE, "", None)
        self.addCleanup(self.relay.model_routes.strata_counter.close)
        # Same provider and model under two distinct host-authorized route tokens.
        spec = dict(base_url=f"http://127.0.0.1:{self.peer.server_port}/v1", model=MODEL,
                    context_window=LARGE, max_output_tokens=0, output_budget_tokens=0, api_key="", retry_limit=1)
        self.relay.model_routes.replace(dict(op="routes", routes={"first": spec, "second": spec}))
        self.context = dict(agent_id=AGENT, session_id=AGENT, agent_role="component_lead", project_id="p",
                            task_id="task", host_os="fixture", shell="fixture", cwd=str(root),
                            workspace_roots=[str(root)], sandbox="read-only")
        self.publish()
        self.events = []
        capture = patch.object(guard, "event", lambda **event: self.events.append(event))
        capture.start()
        self.addCleanup(capture.stop)

    def publish(self, route="first", **changes):
        row = dict(thread=THREAD, project="p", role=self.context["agent_role"], target=LARGE,
                   budgetPolicy=dict(window=LARGE,reserve=4096,margin=8), modelRoute=route, modelProfileId="same", pinnedContext={**self.context, **changes})
        policy = dict(version=2, agents={AGENT: row}, projectSessions={"p": [{"id": AGENT}]},
                      executionPolicy={"version": 1, "mode": "serial"})
        self.relay.policy.write_bytes(encode(policy))

    def send(self, body, receipt=None):
        client = http.client.HTTPConnection("127.0.0.1", self.relay.server_port, timeout=5)
        try:
            headers = {"thread-id": THREAD}
            if receipt is not None:
                headers[HEADER] = receipt
            client.request("POST", "/guard/responses", encode(body), headers)
            with client.getresponse() as response:
                issued = response.headers.get_all(HEADER, [])
                self.assertEqual(len(issued), int(response.status == 422))
                self.responses.token = issued[0] if issued else None
                if issued:
                    self.assertRegex(issued[0], r"^[0-9a-f]{64}$")
                    self.assertEqual(response.getheader("Cache-Control"),"no-store")
                return response.status, response.read()
        finally:
            client.close()

    def denied(self, payload, code=400, receipt=None):
        before = list(self.peer.paths)
        status, wire = self.send(payload,receipt)
        self.assertEqual(status, code, wire)
        self.assertEqual(self.peer.paths, before, "An ineligible request reached counting or inference")


class NativeCorrectionTests(RelayFixture):
    def rejected(self, turn="turn-1"):
        self.peer.item = CALL
        status, wire = self.send(request(turn))
        self.assertEqual(status, 422, wire)
        self.assertEqual(json.loads(wire)["error"]["code"], "tool_rejected")
        self.assertNotIn(self.responses.token.encode(),wire)
        for value in (CALL["name"],CALL["id"],CALL["call_id"],"output_item"):
            self.assertNotIn(value.encode(),wire)
        self.peer.item = ANSWER
        return self.responses.token

    def test_concurrent_one_use_and_normal_new_turn(self):
        receipt = self.rejected()
        payload = request()
        gate = threading.Barrier(2)

        def submit():
            gate.wait(timeout=5)
            return self.send(payload,receipt)[0]

        with ThreadPoolExecutor(max_workers=2) as pool:
            pair = [pool.submit(submit) for _ in range(2)]
            self.assertEqual(sorted(f.result() for f in pair), [200, 400])
        self.denied(payload,receipt=receipt)
        self.assertEqual(self.peer.paths, ["/v1/responses/input_tokens", "/v1/responses"] * 2)
        self.assertEqual(sum(e.get("recovery") == "native_correction" for e in self.events), 1)
        self.publish(task_id="new-task")
        status, wire = self.send(request("new-turn", [USER, {"role": "user", "content": "New question"}]))
        self.assertEqual(status, 200, wire)
        self.assertIn(b"fixture recovered", wire)
        for payload in self.peer.requests:
            self.assertNotIn(receipt.encode(), payload)
            self.assertNotIn(CALL["call_id"].encode(), payload)
        self.assertNotIn(receipt,str(self.events))
        ledger = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in ledger.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows], [False, True, False])
        self.assertEqual(rows[0]["task"], rows[1]["task"])
        self.assertNotEqual(rows[1]["task"], rows[2]["task"])

    def test_receipt_requires_original_turn_and_binding(self):
        receipt = self.rejected()
        self.denied(request())
        for payload in (request("other-turn"), request(stream=False),request(client_metadata={}),
                        request(items=[USER,dict(role="user",content="altered")]),
                        request(max_output_tokens=100), request(instructions="altered"),request(temperature=0.7),
                        request(tools=[TOOL, dict(TOOL,name="list_directory")]),
                        request(tools=[dict(TOOL, parameters={"type":"object","required":["path"]})])):
            self.denied(payload,receipt=receipt)
        for altered in (receipt[:63], "X"*64, "0"*64, receipt+","+receipt):
            self.denied(request(),receipt=altered)
        for changes in (dict(sandbox="workspace-write"), dict(task_id="different-task"), dict(route="second")):
            self.publish(**changes)
            self.denied(request(),receipt=receipt)
        self.publish()
        self.assertEqual(self.send(request(),receipt)[0], 200)

    def test_restart_rejects_unconsumed_header_and_allows_independent_turn(self):
        receipt = self.rejected()
        # Reopen the same profile on a fresh HTTP handler with no live retry table.
        old = self.relay
        old.shutdown()
        self.relay = self.listen(guard.Handler)
        self.relay.route, self.relay.policy = old.route, old.policy
        self.relay.model_routes = old.model_routes
        self.denied(request(),receipt=receipt)
        self.denied(request())
        self.publish(task_id="new-task")
        question = {"role": "user", "content": "Independent request after restart"}
        self.denied(request("new-turn",[USER,question]),receipt=receipt)
        status, wire = self.send(request("new-turn", [USER,question]))
        self.assertEqual(status, 200, wire)
        self.assertIn(b"fixture recovered", wire)
        self.assertEqual(self.peer.paths, ["/v1/responses/input_tokens", "/v1/responses"] * 2)
        for raw in self.peer.requests[-2:]:
            self.assertNotIn(receipt.encode(),raw)
            self.assertNotIn(CALL["call_id"].encode(),raw)
            self.assertIn(question, json.loads(raw)["input"])
        ledger = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in ledger.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows], [False, False])
        self.assertNotEqual(rows[0]["task"], rows[1]["task"])

    def test_no_header_replay_after_redemption_even_across_restart(self):
        receipt = self.rejected()
        call = dict(CALL,name="read_file",id="fc_success", call_id="call_real",arguments='{"path":"file.txt"}')
        self.peer.item = call
        self.assertEqual(self.send(request(),receipt)[0],200)
        self.denied(request())
        # Stable identity is independent of field order and transport metadata.
        payload = request()
        payload["client_metadata"]["request_label"] = "another"
        self.denied(dict(reversed(list(payload.items()))))
        old = self.relay
        old.shutdown()
        self.relay = self.listen(guard.Handler)
        self.relay.route, self.relay.policy = old.route, old.policy
        self.relay.model_routes = old.model_routes
        self.publish(route="second")
        self.denied(request())
        self.denied(request(),receipt=receipt)
        self.peer.item = ANSWER
        result = dict(type="function_call_output", call_id=call["call_id"],output="one actual result")
        status,wire = self.send(request(items=[USER,call,result]))
        self.assertEqual(status,200,wire)
        self.assertIn(result,json.loads(self.peer.requests[-1])["input"])
        usage = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in usage.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows],[False,True,False])

    def test_ambiguous_initial_frames_cannot_trigger_correction(self):
        original = packets(*frames(CALL))
        duplicate = original.replace(b'"id":', b'"id":"conflict","id":', 1)
        for n, raw in enumerate((b"event: error\n" + original, duplicate)):
            self.peer.wire = raw
            status, wire = self.send(request(f"bad-frame-{n}"))
            self.assertEqual(status, 400, wire)
            self.assertIsNone(self.responses.token)

    def test_single_unregistered_call_checks_every_wire_identity(self):
        begin, done, end = frames(CALL)
        bad = "overwritten"
        added = dict(type="response.output_item.added",output_index=0,
                     item=dict(CALL,status="in_progress",arguments=""))
        args = dict(type="response.function_call_arguments.done",item_id=CALL["id"],
                    output_index=0,arguments=CALL["arguments"])
        variants = [(begin,dict(done,**{field:bad}),end) for field in ("response_id","item_id","call_id")]
        for field in ("response_id","item_id","call_id"):
            variants.extend(((dict(begin,**{field:bad}),done,end), (begin,done,dict(end,**{field:bad})),
                             (begin,dict(added,**{field:bad}),done,end),
                             (begin,added,dict(args,**{field:bad}),done,end)))
        variants.extend(((begin,done,dict(end, response=dict(end["response"],id=bad))),
                         (begin,dict(done,sequence_number=1),end),
                         tuple(frames(dict(CALL,id=CALL["call_id"]))),
                         tuple(frames(dict(CALL,call_id=begin["response"]["id"])))))
        for n,variant in enumerate(variants):
            with self.subTest(index=n):
                self.peer.wire = packets(*variant)
                turn = f"bad-identity-{n}"
                before = len(self.peer.paths)
                status, body = self.send(request(turn))
                self.assertEqual(status,400,body)
                self.assertIsNone(self.responses.token)
                self.assertNotIn(b"response.output_item",body)
                self.assertEqual(self.peer.paths[before:],["/v1/responses/input_tokens","/v1/responses"])
                self.denied(request(turn), receipt="ab"*32)
        usage = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in usage.read_bytes().splitlines()]
        self.assertEqual([r["retry"] for r in rows],[False]*len(variants))

    def test_memory_work_cannot_borrow_foreground_identity(self):
        receipt = self.rejected()
        for trigger in (dict(request_kind="memory"), dict(request_kind="turn", thread_source="memory_consolidation")):
            for header in (None,receipt):
                payload = request()
                payload["client_metadata"]["x-codex-turn-metadata"] = json.dumps(
                    dict(thread_id=THREAD, turn_id="turn-1", **trigger))
                self.denied(payload, 409,header)

    def test_frozen_policy_bounds_output_and_requires_a_valid_snapshot(self):
        self.peer.item = ANSWER
        policy = json.loads(self.relay.policy.read_bytes())
        row = policy["agents"][AGENT]
        limits = dict(window=16384,reserve=2917,margin=19)
        row["budgetPolicy"] = limits
        self.relay.policy.write_bytes(encode(policy))
        for n, requested in enumerate((8192, 900)):
            status, wire = self.send(request(f"budget-{n}",max_output_tokens=requested))
            self.assertEqual(status,200,wire)
            reserve = min(requested,2917)
            self.assertEqual(json.loads(self.peer.requests[-1])["max_output_tokens"],reserve)
            admission = [e for e in self.events if e["kind"] == "checked"][-1]
            self.assertEqual((admission["effective"],admission["inputLimit"]),(16384,16384-reserve-19))
        self.assertEqual(guard.request_limits(limits,8192,9000),(8192,2048,6125))
        for bad in (dict(limits,reserve=True),dict(limits,window=0),dict(limits,margin=-1),None):
            row["budgetPolicy"] = bad
            self.relay.policy.write_bytes(encode(policy))
            self.denied(request())

    def test_plan_requires_current_grant_and_bare_registration(self):
        self.peer.item = ANSWER
        plan = dict(type="function",name="update_plan")
        controls = {"read_file":{"line_count":"quantity"}}
        for n,(facts,expected) in enumerate((({},False),({"allow_plan":True},True),
                ({"allow_plan":True,"verificationOnly":True},False),
                ({"allow_plan":True,"output_only":True},False))):
            self.publish(learnableReadControls=controls,**facts)
            status,wire = self.send(request(f"plan-{n}", tools=[TOOL,plan,dict(plan,namespace="other")]))
            self.assertEqual(status,200,wire)
            for raw in self.peer.requests[-2:]:
                self.assertNotIn(b"learnableReadControls",raw)
                menu = json.loads(raw)["tools"]
                self.assertEqual(sum(t["name"] == "update_plan" for t in menu),int(expected))
                self.assertTrue(all("namespace" not in t for t in menu))

    def test_shared_task_retry_allowance(self):
        first = self.rejected()
        self.assertEqual(self.send(request(),first)[0], 200)
        second = self.rejected("turn-2")
        self.assertNotEqual(first, second)
        before = self.peer.paths.count("/v1/responses")
        status, _ = self.send(request("turn-2"),second)
        self.assertEqual(status, 400)
        self.assertEqual(self.peer.paths.count("/v1/responses"), before)


class ReceiptTableTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.ledger = guard.task_usage.Ledger(Path(tmp.name)/"usage.jsonl")
        self.table = guard.NativeCorrections(self.ledger)
        self.key = (AGENT,THREAD,"turn-1")
        self.billing = "ab"*32

    def issue(self,key):
        return self.table.issue(key,b"bound",self.billing,"selection",proposal=bytes(32))

    def test_consumed_turn_cannot_reissue_after_pending_ttl(self):
        with patch.object(guard, "time") as clock:
            clock.monotonic.return_value = 1
            receipt = hashlib.sha256(bytes.fromhex(self.issue(self.key))).digest()
            self.assertEqual(self.table.consume(self.key,b"bound",self.billing,receipt,proposal=bytes(32)),"selection")
            clock.monotonic.return_value += 1801
            self.assertTrue(self.issue((AGENT, THREAD, "turn-2")))
            self.assertFalse(self.issue(self.key))
            with self.assertRaises(ValueError):
                self.table.consume(self.key,b"bound",self.billing,receipt,proposal=bytes(32))

    def test_expiry_does_not_reopen_a_stale_receipt(self):
        with patch.object(guard, "time") as clock:
            clock.monotonic.return_value = 1
            receipt = hashlib.sha256(bytes.fromhex(self.issue(self.key))).digest()
            self.assertFalse(self.issue(self.key))
            for other in (("other-agent", THREAD, "turn-1"), (AGENT, "other-thread", "turn-1")):
                with self.assertRaises(ValueError):
                    self.table.consume(other,b"bound",self.billing,receipt,proposal=bytes(32))
            clock.monotonic.return_value += 1801
            with self.assertRaises(ValueError):
                self.table.consume(self.key,b"bound",self.billing,receipt,proposal=bytes(32))
            self.assertFalse(self.issue(self.key))

    def test_abandoned_receipts_free_capacity_only_after_expiry(self):
        self.table = guard.NativeCorrections(unittest.mock.Mock())
        with patch.object(guard, "time") as clock:
            clock.monotonic.return_value = 100
            for n in range(512):
                self.assertTrue(self.issue((AGENT, THREAD, str(n))))
            fresh = (AGENT, THREAD, "new")
            clock.monotonic.return_value += 1799
            self.assertFalse(self.issue(fresh))
            clock.monotonic.return_value += 2
            self.assertTrue(self.issue(fresh))


if __name__ == "__main__":
    unittest.main()
