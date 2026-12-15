"""One native correction per authorized turn, using the real relay and an offline peer."""
from concurrent.futures import ThreadPoolExecutor
import http.client
from http.server import ThreadingHTTPServer
import io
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
TOOL = {"type": "function", "name": "mcp__gamesprout_project__read_file"}
MARKER = guard.tool_rejection.NAME


def request(turn="turn-1", items=None, **overrides):
    info = dict(thread_id=THREAD, turn_id=turn, request_kind="turn")
    meta = {"thread_id": THREAD, "turn_id": turn, "x-codex-turn-metadata": json.dumps(info)}
    return dict({"model": MODEL, "stream": True, "tools": [TOOL], "input": items or [USER],
                 "client_metadata": meta}, **overrides)


class Peer(Responses):
    def do_POST(self):
        self.server.requests.append(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.paths.append(self.path)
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
                   modelRoute=route, modelProfileId="same", pinnedContext={**self.context, **changes})
        policy = dict(version=2, agents={AGENT: row}, projectSessions={"p": [{"id": AGENT}]},
                      executionPolicy={"version": 1, "mode": "serial"})
        self.relay.policy.write_bytes(encode(policy))

    def send(self, body):
        client = http.client.HTTPConnection("127.0.0.1", self.relay.server_port, timeout=5)
        try:
            client.request("POST", "/guard/responses", encode(body), {"thread-id": THREAD})
            with client.getresponse() as response:
                return response.status, response.read()
        finally:
            client.close()

    def denied(self, payload, code=400):
        before = list(self.peer.paths)
        status, wire = self.send(payload)
        self.assertEqual(status, code, wire)
        self.assertEqual(self.peer.paths, before, "An ineligible request reached counting or inference")


class NativeCorrectionTests(RelayFixture):
    def rejected(self, turn="turn-1"):
        self.peer.item = CALL
        status, wire = self.send(request(turn))
        self.assertEqual(status, 200, wire)
        response, = [e["response"] for _, e in guard.response_packets(io.BytesIO(wire))
                     if isinstance(e, dict) and e["type"] == "response.completed"]
        call, = response["output"]
        self.assertEqual((call["name"], call["arguments"]), (MARKER, "{}"))
        self.assertRegex(call["call_id"], r"^call_[0-9a-f]{32}$")
        self.assertNotEqual(call["call_id"], CALL["call_id"])
        self.peer.item = ANSWER
        receipt = dict(type="function_call_output", call_id=call["call_id"], output="unsupported call: " + MARKER)
        return [USER, call, receipt]

    def test_concurrent_one_use_and_normal_new_turn(self):
        history = self.rejected()
        payload = request(items=history)
        gate = threading.Barrier(2)

        def submit():
            gate.wait(timeout=5)
            return self.send(payload)[0]

        with ThreadPoolExecutor(max_workers=2) as pool:
            pair = [pool.submit(submit) for _ in range(2)]
            self.assertEqual(sorted(f.result() for f in pair), [200, 400])
        self.denied(payload)
        self.assertEqual(self.peer.paths, ["/v1/responses/input_tokens", "/v1/responses"] * 2)
        self.assertEqual(sum(e.get("recovery") == "native_correction" for e in self.events), 1)
        self.publish(task_id="new-task")
        status, wire = self.send(request("new-turn", history + [{"role": "user", "content": "New question"}]))
        self.assertEqual(status, 200, wire)
        self.assertIn(b"fixture recovered", wire)
        for payload in self.peer.requests:
            self.assertNotIn(MARKER.encode(), payload)
            self.assertNotIn(history[-1]["call_id"].encode(), payload)
        ledger = self.relay.policy.with_name("provider-usage.jsonl")
        rows = [json.loads(line) for line in ledger.read_bytes().splitlines()]
        self.assertEqual([row["retry"] for row in rows], [False, True, False])
        self.assertEqual(rows[0]["task"], rows[1]["task"])
        self.assertNotEqual(rows[1]["task"], rows[2]["task"])

    def test_receipt_requires_original_turn_and_binding(self):
        items = self.rejected()
        self.denied(request("other-turn", items))
        self.denied(request(items=items, stream=False))
        self.denied(request(items=items, client_metadata={}))
        self.denied(request(items=items, tools=[TOOL, {"type": "function", "name": MARKER}]))
        self.denied(request(items=items, tools=[dict(TOOL, parameters={"type":"object", "required":["path"]})]))
        self.denied(request(items=items[:-1] + [dict(items[-1], output="executed")]))
        self.denied(request(items=items[:-1] + [dict(items[-1], call_id="alien")]))
        self.publish(sandbox="workspace-write")
        self.denied(request(items=items))
        self.publish(task_id="different-task")
        self.denied(request(items=items))
        self.publish(route="second")
        self.denied(request(items=items))
        self.publish()
        self.assertEqual(self.send(request(items=items))[0], 200)

    def test_ambiguous_initial_frames_cannot_trigger_correction(self):
        original = packets(*frames(CALL))
        duplicate = original.replace(b'"id":', b'"id":"conflict","id":', 1)
        for n, raw in enumerate((b"event: error\n" + original, duplicate)):
            self.peer.wire = raw
            status, wire = self.send(request(f"bad-frame-{n}"))
            self.assertEqual(status, 400, wire)
            self.assertNotIn(MARKER.encode(), wire)

    def test_memory_work_cannot_borrow_foreground_identity(self):
        items = self.rejected()
        for trigger in (dict(request_kind="memory"), dict(request_kind="turn", thread_source="memory_consolidation")):
            for history in ([USER], items):
                payload = request(items=history)
                payload["client_metadata"]["x-codex-turn-metadata"] = json.dumps(
                    dict(thread_id=THREAD, turn_id="turn-1", **trigger))
                self.denied(payload, 409)

    def test_shared_task_retry_allowance(self):
        first = self.rejected()
        self.assertEqual(self.send(request(items=first))[0], 200)
        second = self.rejected("turn-2")
        self.assertNotEqual(first[-1]["call_id"], second[-1]["call_id"])
        before = self.peer.paths.count("/v1/responses")
        status, _ = self.send(request("turn-2", second))
        self.assertEqual(status, 400)
        self.assertEqual(self.peer.paths.count("/v1/responses"), before)


class ReceiptTableTests(unittest.TestCase):
    def test_expiry_does_not_reopen_a_stale_receipt(self):
        table = guard.NativeCorrections()
        key = (AGENT, THREAD, "turn-1")
        call_id = "call_" + "a" * 32
        items = [dict(CALL, name=MARKER, call_id=call_id, arguments="{}"),
                 dict(type="function_call_output", call_id=call_id, output="unsupported call: " + MARKER)]
        self.assertTrue(table.has_receipt(items))
        self.assertFalse(table.has_receipt(items + [USER]))
        self.assertTrue(guard.tool_rejection.matching_output(items, call_id))
        with patch.object(guard, "time") as clock:
            clock.monotonic.return_value = 1
            self.assertTrue(table.issue(key, b"bound", call_id))
            self.assertFalse(table.issue(key, b"bound", call_id))
            for other in (("other-agent", THREAD, "turn-1"), (AGENT, "other-thread", "turn-1")):
                with self.assertRaises(ValueError):
                    table.consume(other, b"bound", items)
            clock.monotonic.return_value += 1801
            with self.assertRaises(ValueError):
                table.consume(key, b"bound", items)

    def test_abandoned_receipts_free_capacity_only_after_expiry(self):
        table = guard.NativeCorrections()
        with patch.object(guard, "time") as clock:
            clock.monotonic.return_value = 100
            for n in range(512):
                self.assertTrue(table.issue((AGENT, THREAD, str(n)), b"bound", f"call_{n:032x}"))
            fresh = (AGENT, THREAD, "new")
            clock.monotonic.return_value += 1799
            self.assertFalse(table.issue(fresh, b"bound", "call_" + "c" * 32))
            clock.monotonic.return_value += 2
            self.assertTrue(table.issue(fresh, b"bound", "call_" + "c" * 32))


if __name__ == "__main__":
    unittest.main()
