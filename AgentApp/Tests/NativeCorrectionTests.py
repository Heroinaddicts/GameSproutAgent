"""One native correction per authorized turn, using the real relay and an offline peer."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import http.client
from http.server import ThreadingHTTPServer
import hashlib
import json
from pathlib import Path
import sqlite3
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


def request(turn="turn-1", items=None, *, thread=THREAD, **overrides):
    info = dict(thread_id=thread, turn_id=turn, request_kind="turn")
    meta = {"thread_id": thread, "turn_id": turn, "x-codex-turn-metadata": json.dumps(info)}
    return dict({"model": MODEL, "stream": True, "tools": [TOOL], "input": items or [USER],
                 "client_metadata": meta}, **overrides)


class Peer(Responses):
    def do_POST(self):
        self.server.requests.append(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.paths.append(self.path)
        self.server.forwarded_headers.extend(self.headers.get_all(HEADER, []))
        if self.path == "/v1/responses/input_tokens":
            return self.reply(encode({"input_tokens": getattr(self.server, "input_tokens", 300)}))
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

    def publish(self, route="first", *, thread=THREAD, **changes):
        row = dict(thread=thread, project="p", role=self.context["agent_role"], target=LARGE,
                   budgetPolicy=dict(window=LARGE,reserve=4096,margin=8), modelRoute=route, modelProfileId="same", pinnedContext={**self.context, **changes})
        policy = dict(version=2, agents={AGENT: row}, projectSessions={"p": [{"id": AGENT}]},
                      executionPolicy={"version": 1, "mode": "serial"})
        self.relay.policy.write_bytes(encode(policy))

    def send(self, body, receipt=None, *, thread=THREAD):
        client = http.client.HTTPConnection("127.0.0.1", self.relay.server_port, timeout=5)
        try:
            headers = {"thread-id": thread}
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


class BudgetAdmissionTests(RelayFixture):
    def setUp(self):
        super().setUp()
        self.peer.item = ANSWER
        # Start a cold relay over both a settled receipt and a live, nonzero hold.
        self.ledger = guard.task_usage.Ledger(self.relay.policy.with_name("provider-usage.jsonl"))
        def reserve():
            return self.ledger.reserve(guard.task_usage.identity(self.context), "deepseek-flash",
                                       (0, 0, 1), False, 300, 22)
        self.ledger.finish(reserve(), dict(input=300, cached=0, output=22))
        self.pending = reserve()
        self.check_pending()

    def check_pending(self):
        with closing(sqlite3.connect(self.ledger.holds)) as db:
            self.assertEqual(db.execute("SELECT attempt, amount>0 FROM holds").fetchall(), [(self.pending, 1)])

    def rejected(self, *, stream=True, invalid_count=False):
        files = (self.ledger.path, self.ledger.holds)
        before = [p.read_bytes() for p in files]
        status, wire = self.send(request(stream=stream))
        self.assertEqual(status, 400, wire)
        self.assertEqual(self.peer.paths, ["/v1/responses/input_tokens"] if invalid_count or not stream else [])
        self.assertEqual([p.read_bytes() for p in files], before)
        self.check_pending()
        error = json.loads(wire)["error"]
        self.assertEqual(error["code"], "budget_guard")
        event, = [e for e in self.events if e.get("kind") in ("error", "checked")]
        self.assertEqual(event["agent"], AGENT)
        if stream:
            self.assertEqual(event["kind"], "error")
        else:
            # JSON has no correction lookup. The reservation follows successful counting.
            self.assertEqual((event["kind"], event["input"], event["rejected"]), ("checked", 300, True))
        self.assertFalse(any(e.get("kind") == "usage" for e in self.events))
        messages = error["message"], event["decision"]
        for message in messages:
            for private in (self.ledger.path.parent.parent.name, self.pending, "private-journal",
                            "OperationalError", "DatabaseError", "Traceback"):
                self.assertNotIn(private, message)
            if not invalid_count:
                self.assertNotIn("输入计数失败", message)
        return messages

    def test_version_mismatch_preserves_both_files_and_identifies_the_pair(self):
        for version, stream in ((1, True), (37, True), (1, False)):
            with self.subTest(actual=version, stream=stream):
                self.events.clear()
                self.peer.paths.clear()
                with closing(sqlite3.connect(self.ledger.holds)) as db:
                    db.execute(f"PRAGMA user_version={version}")
                for message in self.rejected(stream=stream):
                    self.assertIn("预算预留库版本不匹配", message)
                    self.assertRegex(message, rf"实际[^0-9]*{version}(?![0-9])")
                    self.assertRegex(message, r"要求[^0-9]*2(?![0-9])")
                    for term in ("退出", "流水", "成对", "归档", "初始化", "未核实", "额度"):
                        self.assertIn(term, message)

    def check_ledger_failure(self, *, stream=True):
        for message in self.rejected(stream=stream):
            self.assertNotIn("版本不匹配", message)
            for term in ("预算", "未核实", "额度"):
                self.assertIn(term, message)

    def test_unfinished_journal_keeps_unknown_usage_reserved(self):
        with self.ledger.path.open("ab") as journal:
            journal.write(b"private-journal")
        self.check_ledger_failure()

    def test_failed_reservation_after_count_hides_the_database_error(self):
        with closing(sqlite3.connect(self.ledger.holds)) as db:
            db.execute("""CREATE TRIGGER refuse_reservation BEFORE INSERT ON holds
                          BEGIN SELECT RAISE(ABORT, 'private-journal'); END""")
        self.check_ledger_failure(stream=False)

    def test_invalid_count_is_a_count_failure_without_generation(self):
        self.peer.input_tokens = -1
        message, decision = self.rejected(invalid_count=True)
        self.assertIn("输入", message)
        self.assertIn("输入计数失败", decision)
        self.assertNotIn("预算预留库", message + decision)

    def test_current_pair_counts_and_generates_once_without_releasing_other_holds(self):
        with closing(sqlite3.connect(self.ledger.holds)) as db:
            self.assertEqual(db.execute("PRAGMA user_version").fetchone(), (2,))
        before = self.ledger.path.read_bytes()
        status, wire = self.send(request())
        self.assertEqual(status, 200, wire)
        self.assertIn(b"fixture recovered", wire)
        self.assertEqual(self.peer.paths, ["/v1/responses/input_tokens", "/v1/responses"])
        self.assertFalse(any(e.get("kind") == "error" for e in self.events))
        checked, = [e for e in self.events if e.get("kind") == "checked"]
        self.assertEqual((checked["input"], checked["rejected"]), (300, False))
        after = self.ledger.path.read_bytes()
        self.assertTrue(after.startswith(before))
        row, = after[len(before):].splitlines()
        self.assertIs(json.loads(row)["retry"], False)
        self.check_pending()


class CorrectionProofTests(unittest.TestCase):
    def proof(self, events, expected="", *, batch=False, items=None):
        body = guard.BufferedStream(packets(*events))
        before = encode([e for _, e in body.frames])
        payload = request(items=items)
        reason = guard.tool_rejection.rejection_reason(body, payload, batch=batch)
        self.assertEqual(reason, expected)
        self.assertEqual(guard.tool_rejection.eligible(body, payload, batch=batch), not expected)
        self.assertEqual(encode([e for _, e in body.frames]), before)
        self.assertEqual(bytes(body), packets(*events))

    def test_optional_metadata_keeps_every_operation_and_observed_identity(self):
        calls = [dict(CALL, name=f"operation_{i}", id=f"item_{i}", call_id=f"call_{i}",
                      arguments=json.dumps({"page": i, "enabled": True})) for i in range(6)]
        begin, *done, end = frames(*calls)
        final = []
        for index, item in enumerate(calls):
            done[index]["obfuscation"] = "benign"
            snapshot = dict(item, namespace="", encrypted_content=None,
                            arguments=json.dumps({"enabled": True, "page": index},separators=(",",":")))
            snapshot.pop("status")
            if index % 2:
                snapshot.pop("id")
            else:
                done[index]["item"] = dict(item, id=None)
            self.assertTrue(guard.tool_rejection.same_completed_call(done[index]["item"], snapshot))
            final.append(snapshot)
        end["response"]["output"] = final
        wire = [begin, *done, end]
        self.proof(wire, batch=True)
        self.proof(wire, "batch_mismatch")
        for item in calls:
            for collision in (dict(type="function_call_output", call_id=item["call_id"]),
                              dict(type="item_reference", id=item["id"])):
                self.proof(wire, "history_conflict", batch=True, items=[USER, collision])
        self.proof([begin, *done[:-1], end], "incomplete_output", batch=True)
        self.proof([begin, done[1], done[0], *done[2:], end], "output_order_conflict", batch=True)
        final[1]["id"] = "conflicting_id"
        self.assertFalse(guard.tool_rejection.same_completed_call(done[1]["item"], final[1]))
        self.proof(wire, "item_id_conflict", batch=True)

    def test_same_completed_call_validates_even_identical_copies(self):
        same = guard.tool_rejection.same_completed_call
        self.assertTrue(same(CALL, CALL))
        for change in (dict(type="message"), dict(name=""), dict(call_id=""), dict(id=""),
                       dict(status="in_progress"), dict(status="failed"),
                       dict(arguments="[]"), dict(arguments='{"a":0,"a":0}'), dict(arguments='{"a":NaN}'),
                       dict(error={"code":"blocked"})):
            with self.subTest(fields=list(change)):
                broken = dict(CALL, **change)
                self.assertFalse(same(broken, broken))
        self.assertFalse(same(CALL, dict(CALL, id="different")))
        self.assertFalse(same(CALL, dict(CALL, arguments="{}")))
        self.assertFalse(same(CALL, dict(CALL, status="incomplete")))

    def test_matching_registered_namespace_and_metadata_are_preserved_only_for_dispatch(self):
        same = guard.tool_rejection.same_completed_call
        registered = dict(CALL, namespace="catalog", internal_chat_message_metadata_passthrough={"turn_id":"t"})
        self.assertTrue(same(registered, dict(registered)))
        self.assertTrue(same(registered, dict(registered, encrypted_content=None)))
        self.assertFalse(same(registered, dict(registered, namespace="other")))
        self.assertFalse(same(registered, dict(registered, internal_chat_message_metadata_passthrough=None)))
        self.assertFalse(same(dict(registered, metadata={"index":1}), dict(registered, metadata={"index":True})))
        self.proof(frames(registered), "unsupported_call_fields")
        alias = dict(CALL, id=CALL["call_id"])
        self.assertTrue(same(alias, dict(alias)))
        self.proof(frames(alias), "duplicate_identity")

    def test_argument_fragments_and_terminal_must_describe_one_call(self):
        call = dict(CALL, arguments='{"value":true}')
        begin, done, end = frames(call)
        added = dict(type="response.output_item.added", output_index=0,
                     item=dict(call, arguments="", status="in_progress", namespace=None))
        ref = dict(output_index=0, item_id=call["id"], call_id=call["call_id"])
        delta = dict(type="response.function_call_arguments.delta", delta=call["arguments"], **ref)
        args = dict(type="response.function_call_arguments.done", arguments=call["arguments"], **ref)
        self.proof([begin, added, delta, args, done, end])
        self.proof([begin, added, delta, done, end], "incomplete_arguments")
        self.proof([begin, added, dict(delta, item_id="foreign"), args, done, end], "item_id_conflict")
        self.proof([begin, added, delta, dict(args, call_id="foreign"), done, end], "call_id_conflict")
        self.proof([begin, added, delta, dict(args, arguments='{"value":1}'), done, end], "argument_conflict")
        self.proof([begin, done], "missing_terminal")
        self.proof([begin, done, end, end], "trailing_event")
        self.proof([begin, dict(done, response_id="other"), end], "response_id_conflict")
        self.proof([begin, dict(done, sequence_number=1), end], "partial_sequence")
        self.proof([begin, dict(done, item=dict(call, status="incomplete")), end], "incomplete_item")
        self.proof([begin, dict(done, item=dict(call, arguments='{"secret":1,"secret":2}')), end],
                   "duplicate_argument_field")
        for field, value, code in (("arguments",'{"value":1}',"argument_conflict"),
                                  ("name","different","name_conflict"), ("call_id","other","call_id_conflict")):
            altered = dict(end, response=dict(end["response"], output=[dict(call, **{field:value})]))
            self.assertFalse(guard.tool_rejection.same_completed_call(call, altered["response"]["output"][0]))
            self.proof([begin, done, altered], code)
        precise = dict(call, arguments='{"value":1.0000000000000001}')
        begin, done, end = frames(precise)
        self.proof([begin, dict(done, item=dict(precise, arguments='{"value":1.0}')), end], "argument_conflict")
        self.proof([begin, dict(done, item=dict(precise, arguments='{"value":1e999}')), end], "invalid_arguments")

    def test_only_the_bound_turn_and_its_retained_receipts_reserve_ids(self):
        policy = guard.BatchPolicy("project", request())
        turn = dict(thread_id=THREAD, turn_id="current", request_kind="turn")
        old = dict(CALL, internal_chat_message_metadata_passthrough=dict(thread_id=THREAD, turn_id="earlier"))
        items = [USER, old]
        policy.ticket_history = items, turn, THREAD
        wire = frames(CALL)
        self.proof(wire, items=list(policy.identity_history()))
        for current in (dict(call_id=CALL["call_id"]), dict(item_id=CALL["id"]),
                        dict(response_id=wire[0]["response"]["id"])):
            items.append(current)
            self.proof(wire, "history_conflict", items=list(policy.identity_history()))
            items.pop()
        policy.evidence = {"submitted": {CALL["call_id"]: None}}
        self.proof(wire, "history_conflict", items=list(policy.identity_history()))

    def test_only_withheld_progress_can_precede_calls(self):
        note = dict(ANSWER, phase="commentary")
        begin, text, done, end = frames(note, CALL)
        part = dict(note["content"][0], annotations=[], logprobs=None)
        end["response"]["output"] = [dict(note, content=[part]), CALL]
        self.proof([begin, text, done, end])
        self.proof([begin, dict(text, item=ANSWER), done, end], "invalid_progress")
        self.proof([begin, text, done, dict(end, response=dict(end["response"], status="incomplete"))],
                   "incomplete_response")
        part["text"] = "different"
        self.proof([begin, text, done, end], "progress_conflict")
        reasoning = dict(type="reasoning", summary=[], content=None)
        begin, text, done, end = frames(reasoning, CALL)
        end["response"]["output"] = [dict(reasoning, id="reasoning_id", content=[]), CALL]
        self.proof([begin, text, done, end])
        self.proof([begin, text, done, end], "history_conflict", items=[dict(id="reasoning_id")])
        self.proof(frames(CALL,dict(CALL,id="different")), "duplicate_identity", batch=True)


class NativeCorrectionTests(RelayFixture):
    def test_redeemed_single_selection_requires_fresh_ids_and_matching_done(self):
        prior = dict(type="function_call",id="fc_keep",call_id="call_keep",status="completed",
                     name="read_file",arguments='{"path":"before.md"}')
        history = [USER,prior,dict(type="function_call_output",call_id=prior["call_id"],output="done")]
        current = dict(prior,id="fc_fresh",call_id="call_fresh",arguments='{"path":"after.md"}')
        start,done,end = frames(current)
        for case,proposal in (
            ("old-call",frames(dict(current,call_id=prior["call_id"]))),
            ("old-item",frames(dict(current,id=prior["id"]))),
            ("absent",(start,end)),
            ("different",(start,dict(done,item=dict(current,arguments='{"path":"other.md"}')),end)),
        ):
            with self.subTest(case=case):
                self.publish(task_id=case)
                payload = request(case,history)
                self.peer.wire = packets(*frames(CALL))
                self.assertEqual(self.send(payload)[0],422)
                token = self.responses.token
                self.peer.wire = packets(*proposal)
                status,wire = self.send(payload,token)
                self.assertEqual(status,400,wire)
                self.assertNotIn(b"response.output_item",wire)
                self.assertNotIn(b"after.md",wire)
                self.denied(payload,receipt=token)
        self.assertEqual(self.peer.paths.count("/v1/responses"),8)

    def test_withheld_response_proof_requires_an_unambiguous_terminal(self):
        for code in ("empty_output", "max_output_tokens"):
            with self.subTest(code=code):
                begin, end = frames()
                if code == "max_output_tokens":
                    end["type"] = "response.incomplete"
                    end["response"].update(status="incomplete", incomplete_details={"reason": code})
                self.peer.wire = packets(begin, end)
                before = len(self.peer.paths)
                status, raw = self.send(request(code))
                self.assertEqual(status, 400, raw)
                self.assertEqual(self.peer.paths[before:], ["/v1/responses/input_tokens", "/v1/responses"])
                error = json.loads(raw)["error"]
                self.assertEqual((error["code"], error["phase"], error["delivery"]),
                                 (code, "response", "response_complete"))
                self.assertIs(error["tools_released"], False)
                self.assertNotIn(b"output_item", raw)

                # Neither a provider refusal nor a partial or conflicting stream
                # is host evidence that a new work-order turn may be started.
                result = json.loads(encode(end["response"]))
                for events in ((begin,), (begin, end, end), (begin, dict(type="error"), end),
                               (dict(begin, response={"id": "other"}), end)):
                    self.assertIsNone(guard.terminal_evidence(
                        result, guard.BufferedStream(packets(*events)), set()))
                for denial in (dict(refusal="declined"), dict(error={"code":code}),
                               dict(output=[dict(CALL, status="incomplete")])):
                    self.assertIsNone(guard.terminal_evidence(dict(result, **denial), None, set()))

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

    def test_optional_wire_metadata_allows_one_native_correction(self):
        begin, done, end = frames(CALL)
        done["obfuscation"] = "padding"
        snapshot = dict(CALL, namespace="", encrypted_content=None)
        snapshot.pop("status")
        end["response"]["output"] = [snapshot]
        self.peer.wire = packets(begin, done, end)
        receipt = self.rejected("optional-metadata")
        self.peer.wire = None
        payload = request("optional-metadata")
        self.assertEqual(self.send(payload, receipt)[0], 200)
        self.denied(payload, receipt=receipt)
        self.assertEqual(self.peer.paths, ["/v1/responses/input_tokens", "/v1/responses"] * 2)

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
        for payload in (request("other-turn"), request(stream=False),request(client_metadata={})):
            self.denied(payload,receipt=receipt)
        for altered in (receipt[:63], "X"*64, "0"*64, receipt+","+receipt):
            self.denied(request(),receipt=altered)
        # Each changed binding must be challenged with a live receipt. Returning
        # to the original request cannot revive a genuine token already presented.
        for i, overrides in enumerate((
                dict(items=[USER,dict(role="user",content="altered")]),
                dict(max_output_tokens=100), dict(instructions="altered"), dict(temperature=0.7),
                dict(tools=[TOOL, dict(TOOL,name="list_directory")]),
                dict(tools=[dict(TOOL, parameters={"type":"object","required":["path"]})]))):
            turn = f"changed-request-{i}"
            receipt = self.rejected(turn)
            self.denied(request(turn,**overrides),receipt=receipt)
            self.denied(request(turn),receipt=receipt)
        for i, changes in enumerate((dict(sandbox="workspace-write"), dict(task_id="different-task"), dict(route="second"))):
            turn = f"changed-host-{i}"
            receipt = self.rejected(turn)
            self.publish(**changes)
            self.denied(request(turn),receipt=receipt)
            self.publish()
            self.denied(request(turn),receipt=receipt)
        fresh = self.rejected("new-turn")
        self.denied(request("new-turn"),receipt=receipt)
        self.assertEqual(self.send(request("new-turn"),fresh)[0],200)
        self.denied(request("new-turn"),receipt=fresh)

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
