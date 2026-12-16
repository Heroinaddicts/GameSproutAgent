"""Exercise rejected calls via the bundled app-server, real relay and loopback Responses."""
import argparse
import http.client
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
from time import monotonic_ns
from types import SimpleNamespace
from urllib.parse import urlsplit

from CheckNativeContextOverflow import LARGE, Responses, ThreadingHTTPServer, native
from OptionalRemoteCountTests import AGENT, MODEL, Relay, encode


APP = Path(__file__).resolve().parents[1]
MODULE = APP / "Modules/ContextBudgetModule"
sys.path.insert(0, str(MODULE))
import budget_guard as guard_module
import tool_rejection
from BudgetRelayTests import workflow_summary


PRIVATE = "fixture-only-rejected-parameter"
UNKNOWN = "fixture_unknown_reader"
ORPHAN = "fixture-orphan-delta"
KEY = "call_fixture"
USAGE = dict(input_tokens=300, output_tokens=22, total_tokens=322)
CALL = dict(type="function_call", name=UNKNOWN, status="completed", id="fc_bad", call_id=KEY,
            arguments=json.dumps({"path": PRIVATE}))
ANSWER = dict(type="message", id="msg_reply", role="assistant", status="completed",
              content=[dict(type="output_text", text="fixture recovered")])


def packets(*events):
    return b"".join(b"data: " + encode(e) + b"\n\n" for e in events)


def invalid_start(raw, case):
    if case == "conflicting_event":
        return b"event: error\n" + raw
    if case == "duplicate_field":
        return raw.replace(b'data: {', b'data: {"type":"error",', 1)
    return raw


def frames(*items):
    return [dict(type="response.created", response={"id": "resp_fixture"}),
            *(dict(type="response.output_item.done", item=item, output_index=i)
              for i, item in enumerate(items)),
            dict(type="response.completed", response=dict(id="resp_fixture", status="completed",
                                                           output=items, usage=USAGE))]


def eligible(raw,req,*,batch=False):
    try:
        return tool_rejection.eligible(guard_module.BufferedStream(raw),req,batch=batch)
    except ValueError:
        return False


def check_frames():
    req = dict(stream=True, tools=[], input=[])
    begin, done, end = frames(CALL)
    added = dict(type="response.output_item.added", item=dict(CALL, arguments="", status="in_progress"))
    delta = dict(type="response.function_call_arguments.delta", item_id="fc_bad", delta=CALL["arguments"])
    args = dict(type="response.function_call_arguments.done", item_id="fc_bad", arguments=CALL["arguments"])
    raw = packets(begin, added, delta, args, done, end)
    assert eligible(raw, req)
    for bad in (invalid_start(raw, "conflicting_event"), invalid_start(raw, "duplicate_field"),
                packets(begin, done), raw[:-1], raw + packets(done), packets(begin, done, done, end),
                packets(begin, begin, done, end), packets(begin, done, dict(end, item=CALL)),
                packets(begin, done, dict(end, response=dict(end["response"], id="conflict"))),
                packets(begin, added, dict(delta, delta="{}"), args, done, end),
                packets(begin, added, dict(args, item_id="other"), done, end),
                packets(begin, dict(done, item=dict(CALL, name="another")), end),
                packets(begin, dict(type="error"), done, end),
                packets(begin, dict(type="response.cancelled"), done, end),
                packets(*frames(CALL, dict(CALL, call_id="other"))),
                packets(*frames(dict(CALL, error={"code":"permission_denied"}))),
                packets(*frames(dict(CALL, arguments="{"))),
                packets(*frames(dict(CALL, arguments='{"x":1,"x":2}'))),
                packets(*frames(dict(CALL, status="incomplete"))),
                packets(*frames(dict(CALL, call_id=None)))):
        assert not eligible(bad,req), bad
    assert not eligible(raw,dict(req,input=[dict(call_id=KEY)]))
    assert not eligible(raw,dict(req,stream=False))
    print("PASS strict rejection envelope, no replay or parameter disclosure", flush=True)


class Peer(Responses):
    def do_POST(self):
        peer = self.server
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        request = json.loads(raw)
        headers = self.headers.get_all(tool_rejection.HEADER,[])
        if self.path == peer.observer + "/responses":
            peer.request_headers.append(headers)
            # Forward the original bytes. The dispatch record must be pinned
            # to Codex's actual turn ID before the relay opens its snapshot.
            peer.native.append(request)
            if peer.ticket and len(peer.native) == 1:
                ticket = dict(number=1, project="fixture", title="Fixture review", acceptance="Check the receipt",
                              workflowSummary=workflow_summary(2), requester="parent", responder=AGENT, events=[{"action":"create"}, {"action":"accept"}])
                job = dict(owner=AGENT, kind="execute", number=1, revision=2, phase="running",
                           eventId="fixture", turn=request["client_metadata"]["turn_id"])
                (peer.profile / "collaborations").mkdir()
                (peer.profile / "collaborations/1.json").write_bytes(encode(ticket))
                (peer.profile / "collaboration-dispatch.json").write_bytes(encode(dict(jobs=[job])))
            conn = http.client.HTTPConnection("127.0.0.1", peer.endpoint.port, timeout=10)
            try:
                conn.request("POST", peer.endpoint.path + "/responses", raw, dict(self.headers))
                with conn.getresponse() as response:
                    data = response.read()
                    peer.downstream.append(data)
                    peer.codes.append(response.status)
                    issued = response.getheader(tool_rejection.HEADER)
                    peer.receipts.append(issued)
                    self.send_response(response.status)
                    if issued:
                        self.send_header(tool_rejection.HEADER,issued)
                    self.send_header("Content-Type", response.getheader("Content-Type", "application/json"))
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
            finally:
                conn.close()
            return
        assert not headers
        if self.path == "/v1/responses/input_tokens":
            return self.reply(encode(dict(input_tokens=300)))
        if self.path != "/v1/responses":
            return self.send_error(404)
        peer.inferences.append(request)
        n = len(peer.inferences)
        if n > 2:
            return self.send_error(400, "unexpected extra generation")
        if peer.case == "spoof":
            self.send_response(422)
            self.send_header(tool_rejection.HEADER,"a"*64)
            self.send_header("Content-Length","0")
            self.end_headers()
            return
        if peer.case == "permission":
            return self.send_error(403, "fixture permission denied")
        events = frames(dict(CALL, call_id="call_again") if n == 2 else CALL)
        if n == 2 and peer.case != "repeat":
            events = frames(ANSWER)
        elif peer.case == "truncated":
            events.pop()
        elif peer.case == "mixed":
            events = frames(CALL, dict(CALL, name="read_file", call_id="call_read", id="fc_read"))
        elif peer.case == "identity":
            events[1]["response_id"] = "other"
        elif peer.case == "malformed":
            events[1]["item"] = dict(CALL, arguments="{}")
        elif peer.case == "duplicate":
            events.insert(1, events[1])
        elif peer.case == "orphan_delta":
            # No response.output_item.added for this delta. Releasing it before
            # rejecting the following call used to leave the native turn pending.
            events.insert(1, dict(type="response.output_text.delta", delta=ORPHAN))
        elif peer.case == "released":
            text = dict(ANSWER, content=[dict(type="output_text", text="starting")])
            events = frames(text, CALL)
            events[1:1] = [dict(type="response.output_item.added", output_index=0,
                                item=dict(text, status="in_progress", content=[])),
                           dict(type="response.output_text.delta", item_id=text["id"], output_index=0,
                                content_index=0, delta="starting")]
        elif peer.case == "capped":
            events[-1] = dict(type="response.incomplete", response=dict(status="incomplete", output=[CALL],
                               usage=USAGE, incomplete_details=dict(reason="max_output_tokens")))
        elif peer.case == "cancelled":
            events[-1] = dict(type="response.failed", response=dict(status="cancelled", output=[]))
        self.reply(invalid_start(packets(*events), peer.case), "text/event-stream")


def check_case(exe, guard, root, peer, case, run_start):
    started = previous = monotonic_ns()

    def progress(phase):
        nonlocal previous
        now = monotonic_ns()
        print(f"NativeToolRecovery case={case} phase={phase} step_ms={(now-previous)//1_000_000} "
              f"case_ms={(now-started)//1_000_000} run_ms={(now-run_start)//1_000_000}", flush=True)
        previous = now

    progress("start")
    peer.ticket = case.startswith("ticket")
    peer.case, peer.native, peer.inferences = case.removeprefix("ticket_"), [], []
    peer.downstream, peer.receipts, peer.request_headers, peer.codes = [], [], [], []
    peer.profile = root / "profile"
    policy = peer.profile / "budget/sessions.json"
    policy.parent.mkdir(parents=True)
    role = "project_lead" if case == "main" else "component_lead"
    facts = dict(agent_id=AGENT, session_id=AGENT, agent_role=role, project_id="fixture", task_id="local-test",
                 host_os="fixture", shell="fixture", isolated_work_order=peer.ticket, isolated_executor=peer.ticket)
    row = dict(role=role, target=LARGE, budgetPolicy=dict(window=LARGE,reserve=4096,margin=8), thread="starting", project="fixture", pinnedContext=facts)
    policy.write_bytes(encode(dict(version=2, agents={AGENT:row}, projectSessions={"fixture":[dict(id=AGENT)]})))
    env = {k:v for k,v in os.environ.items() if k.upper() in ("PATH","SYSTEMROOT","WINDIR","TEMP","TMP")}
    env.update(AGENTAPP_QWEN_BASE_URL=peer.url, AGENTAPP_RELAY_MODEL=MODEL, AGENTAPP_RELAY_CONTEXT_WINDOW=str(LARGE),
               AGENTAPP_DATA_DIR=str(peer.profile), AGENTAPP_RELAY_RETRY_LIMIT="0" if peer.case == "zero" else "1",
               PYTHONIOENCODING="utf-8", PYTHONDONTWRITEBYTECODE="1")
    relay = Relay(root, policy)
    with subprocess.Popen([sys.executable, "-B", "-u", str(guard), str(policy), "--parent-stdin"], cwd=root,
                          env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0)) as proc:
        reader = threading.Thread(target=relay.read_events, args=(proc.stdout,), daemon=True)
        reader.start()
        try:
            proc.stdin.write(encode(dict(auth_mode="profile", api_key="")) + b"\n")
            proc.stdin.flush()
            peer.endpoint = urlsplit(relay.wait_event("ready")["endpoint"])
            assert peer.endpoint.hostname == "127.0.0.1"
            progress("relay_ready")
            peer.observer = peer.endpoint.path if case != "unmanaged" else "/observer"
            client = SimpleNamespace(policy=policy, endpoint=urlsplit(f"http://127.0.0.1:{peer.server_port}{peer.observer}"))
            with native(exe, root, client, LARGE) as (thread, turn, version):
                progress("native_bound")
                # native.turn bounds the wait for turn/completed to 15 seconds.
                result, compacted, errors = turn("Handle a rejected fixture selection")
                progress("turn_completed")
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
            reader.join(timeout=2)
            assert not reader.is_alive() and proc.returncode == 0
            progress("exit")
    success = case in ("main", "component", "ticket")
    expected = 2 if success or peer.case == "repeat" else 1
    assert len(peer.inferences) == len(peer.native) == expected, (case, result, len(peer.native), len(peer.inferences))
    assert not compacted and not any(errors)
    for req in peer.native:
        meta = json.loads(req["client_metadata"]["x-codex-turn-metadata"])
        assert (meta["request_kind"], meta["thread_id"], meta["turn_id"]) == ("turn", thread, result["id"])
    if expected == 2:
        issued = peer.receipts[0]
        assert peer.codes[0] == 422 and re.fullmatch(r"[0-9a-f]{64}",issued)
        assert peer.request_headers == [[], [issued]] and peer.receipts[1] is None
        assert json.loads(peer.downstream[0])["error"]["code"] == "tool_rejected"
        assert peer.native[0]["input"] == peer.native[1]["input"]
        assert issued not in str((peer.downstream,peer.native,peer.inferences,result,relay.events))
        assert "previous tool proposal was rejected" in str(peer.inferences[1]["input"])
        assert any(e.get("recovery") == "native_correction" for e in relay.events)
        rows = [json.loads(line) for line in (policy.parent / "provider-usage.jsonl").read_bytes().splitlines()]
        assert [r["retry"] for r in rows] == [False, True]
        assert rows[0]["task"] == rows[1]["task"] and rows[0]["request_id"] != rows[1]["request_id"]
        assert all((r["input"], r["output"]) == (300, 22) for r in rows)
    else:
        assert peer.request_headers == [[]]
        if case == "unmanaged":
            assert peer.codes == [422] and peer.receipts[0]
        else:
            assert peer.receipts == [None], peer.case
    if peer.ticket:
        assert any(row.get("workContext", {}).get("number") == 1 for row in relay.events)
    if case == "orphan_delta":
        downstream, = peer.downstream
        assert ORPHAN.encode() not in downstream and b"tool_rejected" not in downstream
        assert errors == [False] and result["error"]["message"] and not result["items"], result
        # The rejected stream still reached the provider. Charge only its one
        # terminal usage report, with no second inference and no synthetic usage.
        row, = (policy.parent / "provider-usage.jsonl").read_bytes().splitlines()
        receipt = json.loads(row)
        usage, = [e for e in relay.events if e["kind"] == "task_usage"]
        assert usage["requestId"] == receipt["request_id"] and usage["task_usage"]["requests"] == 1
        assert (receipt["input"], receipt["output"], receipt["retry"]) == (300, 22, False)
    for data in (peer.downstream, peer.native, peer.inferences, relay.events, result):
        assert all(value not in str(data) for value in (PRIVATE, KEY, "call_again", "fc_bad"))
    assert UNKNOWN not in str(peer.native)
    assert all(i["type"] == "agentMessage" for i in result["items"])
    if success:
        assert result["status"] == "completed" and result["items"][-1]["text"] == "fixture recovered", result
    else:
        assert result["status"] == "failed", result
    print("PASS", version.split()[0], case, result["status"], "native requests", len(peer.native),
          "upstream requests", len(peer.inferences), flush=True)


if __name__ == "__main__":
    run_start = monotonic_ns()
    cases = ("main", "component", "ticket", "repeat", "zero", "truncated", "mixed", "identity",
             "released", "orphan_delta", "conflicting_event", "duplicate_field",
             "capped", "permission", "spoof", "unmanaged", "cancelled", "ticket_mixed",
             "ticket_repeat", "ticket_malformed", "ticket_duplicate", "ticket_zero")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=os.environ.get("AGENTAPP_CODEX_EXE") or
                        APP / "build/arm64/bin/Debug/codex-runtime/codex.exe")
    parser.add_argument("--relay", type=Path, default=MODULE / "budget_guard.py")
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--case", choices=cases, help="Run one native regression in isolation")
    args = parser.parse_args()
    if not args.exe.is_file():
        parser.error("Set --exe to the bundled Codex binary")
    if args.scratch:
        args.scratch.mkdir(parents=True, exist_ok=True)
    check_frames()
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        assert server.server_port not in (8081, 8082)
        server.url = f"http://127.0.0.1:{server.server_port}/v1"
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            for case in ((args.case,) if args.case else cases):
                check_case(args.exe.resolve(), args.relay.resolve(), Path(tmp).resolve() / case, server, case, run_start)
        finally:
            server.shutdown()
            worker.join()
