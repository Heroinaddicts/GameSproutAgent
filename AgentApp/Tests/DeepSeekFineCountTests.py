"""Check the private Responses handler's fine-count path using isolated logical origins."""
import argparse
from contextlib import ExitStack, contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
from pathlib import Path
import socket
import tempfile
import threading
from types import SimpleNamespace
from unittest.mock import patch
from urllib.parse import urlsplit

from BudgetRelayTests import agent_facts, encode, read_facts, request


ORIGIN = "https://api.deepseek.com/v1"
MODEL = "deepseek-fixture"
FINE_PATH = "/anthropic/v1/messages/count_tokens"


def log(root, name, row):
    with (root / (name + ".jsonl")).open("a", encoding="utf-8") as output:
        output.write(json.dumps(row, ensure_ascii=False) + "\n")


class Backend(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        state = self.server.state
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        bearer = self.headers.get_all("Authorization", [])
        other_keys = self.headers.get_all("x-api-key", [])
        authenticated = bearer == ["Bearer " + state.api_key] and not other_keys
        base = urlsplit(state.origin)
        prefix = base.path.rstrip("/")
        if not authenticated:
            status, reply = 401, {"error": {"message": "Unexpected fixture authentication"}}
        elif self.path == FINE_PATH:
            status, reply = state.fine_status, state.fine_body
        elif self.path == prefix + "/responses/input_tokens":
            status, reply = state.count_status, state.count_body
        elif self.path == prefix + "/responses":
            status, reply = state.response_status, state.response_body
        else:
            status, reply = 404, {"error": {"message": "Unknown fixture path"}}
        if callable(reply):
            reply = reply(body)
        row = {"logical_url": f"{base.scheme}://{self.headers['Host']}{self.path}", "path": self.path,
               "authorization_count": len(bearer), "api_key_count": len(other_keys), "auth_matches": authenticated,
               "body": body, "status": status, "response": reply}
        state.records.append(row)
        log(state.root, "upstream", row)
        stream = body.get("stream") is True and self.path.endswith("/responses")
        raw = encode(reply)
        if stream:
            events = [{"type":"response.created","response":{"status":"in_progress","output":[]}}]
            if getattr(state, "text_first", False):
                events.append({"type":"response.output_text.delta","delta":"current progress"})
            events.extend({"type":"response.output_item.done","item":item} for item in reply["output"])
            events.append({"type":"response." + reply["status"],"response":reply})
            raw = b"".join(b"data: " + encode(e) + b"\n\n" for e in events) + b"data: [DONE]\n\n"
        self.send_response(status)
        self.send_header("Content-Type", "text/event-stream" if stream else "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)


@contextmanager
def serving(server):
    worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05})
    worker.start()
    try:
        yield
    finally:
        server.shutdown()
        worker.join()


@contextmanager
def mock_service(root, origin=ORIGIN):
    root = Path(root).resolve()
    root.mkdir(parents=True, exist_ok=True)
    state = SimpleNamespace(
        root=root, origin=origin, api_key="synthetic-fine-count-key", records=[], events=[],
        count_status=404, count_body={"error": {"type": "not_found_error", "message": "Not Found"}},
        fine_status=200, fine_body={"input_tokens": 43000}, response_status=200,
        response_body={"id": "fine-count-reply", "status": "completed",
                       "output": [{"type": "message", "role": "assistant",
                                   "content": [{"type": "output_text", "text": "Both language samples received."}]}],
                       "usage": {"input_tokens": 40777, "output_tokens": 13}},
    )
    with patch.object(socket, "getfqdn", return_value="localhost"), ThreadingHTTPServer(("127.0.0.1", 0), Backend) as server:
        server.state = state
        with serving(server):
            yield state, server


@contextmanager
def harness(guard, root, origin=ORIGIN, model=MODEL, target=131072, window=131072, assigned=None):
    spec = importlib.util.spec_from_file_location("deepseek_fixture_guard", guard)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    with mock_service(root, origin) as (state, upstream), patch.object(socket, "getfqdn", return_value="localhost"), \
            ThreadingHTTPServer(("127.0.0.1", 0), module.Handler) as relay, ExitStack() as stack:
        logical = urlsplit(origin)
        ports = (upstream.server_port, relay.server_port)
        assert not set(ports).intersection((8081, 8082))
        rejected = []

        def allow(host, port):
            if host != "127.0.0.1" or port not in ports:
                rejected.append((host, port))
                raise ConnectionRefusedError("Only the two fixture sockets are reachable")

        def resolve(host, port, *args, **kwargs):
            allow(host, port)
            return [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "", (host, port))]

        def restrict_connect(connect):
            def checked(sock, address):
                allow(*address[:2])
                return connect(sock, address)
            return checked

        def refuse_lookup(host, *args):
            rejected.append((host, "DNS"))
            raise PermissionError("The fixture has no DNS service")

        class LoopbackConnection(http.client.HTTPConnection):
            # Preserve the logical Host header while sending all bytes to the mock HTTP server.
            def connect(self):
                self.sock = socket.create_connection(("127.0.0.1", upstream.server_port), timeout=self.timeout)

        def mapped(url, timeout=40):
            if origin_key(url) != origin_key(logical):
                rejected.append((url.hostname, url.port))
                raise ConnectionRefusedError("The guard requested an unexpected logical origin")
            return LoopbackConnection(url.netloc, timeout=timeout)

        stack.enter_context(patch.object(socket, "getaddrinfo", side_effect=resolve))
        for lookup in ("gethostbyname", "gethostbyname_ex", "gethostbyaddr"):
            stack.enter_context(patch.object(socket, lookup, side_effect=refuse_lookup))
        for method in ("connect", "connect_ex"):
            stack.enter_context(patch.object(socket.socket, method, restrict_connect(getattr(socket.socket, method))))
        stack.enter_context(patch.object(module, "connection", side_effect=mapped))
        relay.route = "/v1"
        relay.policy = state.root / "budget.json"
        relay.projects = state.root / "projects.json"
        facts = {**agent_facts("component", "fixture"), "agent_role": "component_lead", "session_id": "component"}
        if assigned:
            facts.update(isolated_work_order=True, isolated_executor=assigned == "execute")
            relay.ticket_context = lambda *args: ({"ticket":{"number":6,"revision":2,"kind":assigned}}, {})
        relay.policy.write_bytes(encode({"version": 2, "agents": {"component": {"thread": "small", "project": "fixture",
                                        "target": target, "role": "component_lead", "pinnedContext": facts}},
                                        "projectSessions": {"fixture": [{"id": "component"}]}}))
        relay.model_routes = module.ModelRoutes(logical, model, window, "Bearer " + state.api_key, None)
        state.routes, state.policy = relay.model_routes, relay.policy

        def event(**fields):
            state.events.append(fields)
            log(state.root, "events", fields)

        def send(payload):
            endpoint = urlsplit(f"http://127.0.0.1:{relay.server_port}{relay.route}")
            status, body = request(endpoint, payload)
            log(state.root, "client", {"body": payload, "status": status, "response": body})
            return status, body

        stack.enter_context(patch.object(module, "event", side_effect=event))
        stack.enter_context(serving(relay))
        state.request = send
        state.endpoint = urlsplit(f"http://127.0.0.1:{relay.server_port}{relay.route}")
        try:
            yield state
        finally:
            assert not rejected, ("Unexpected logical origin or physical socket", rejected)


def origin_key(url):
    return url.scheme, url.hostname, url.port or (443 if url.scheme == "https" else 80)


def check_core(guard, root):
    spec = importlib.util.spec_from_file_location("ticket_projection_guard", guard)
    projection = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(projection)
    def fragment(role, kinds, *parts):
        return {"role":role,"content":[{"type":"input_text","text":t} for t in parts],
                "internal_chat_message_metadata_passthrough":{"content_item_kinds":kinds}}
    old = fragment("developer",["model_switch.instructions"],"previous-model")
    new = fragment("developer",["model_switch.instructions"],"current-model")
    mixed = fragment("user",["agents_md.instructions","environments.environment_context"],"project-rules","old-cwd")
    extra = fragment("developer",["generic.developer_instructions"],"independent constraint")
    new_order = {"type":"function_call_output","name":"gamesprout_collaboration_event","output":"e"}
    window = projection.ticket_input([old,extra,mixed,new,new_order],4)
    assert window == [extra,{"role":"user","content":mixed["content"][:1]},new,new_order], window
    assert projection.ticket_input([old,extra,new_order,new],2) == [extra,new_order,new]
    assert projection.output_allowance(131072,None,True) == 16384
    assert projection.output_allowance(131072,2048,True) == 2048
    assert projection.output_allowance(131072,None,False) == 4096
    assert projection.output_allowance(8192,None,True) == 2048
    assert projection.output_allowance(8192,10000,True,9000,8000) == 2048
    for kind in ("", "execute", "review"):
        with harness(guard, root / ("first-ticket-" + kind), target=0, window=1048576, assigned=kind) as h:
            policy = json.loads(h.policy.read_bytes())
            directory = "/fixture/reports"
            policy["agents"]["component"]["pinnedContext"]["output_directory"] = directory
            h.policy.write_bytes(encode(policy))
            def long_reply(req):
                budget = req["max_output_tokens"]
                used = min(5200, budget)
                return {"status":"completed" if used == 5200 else "incomplete",
                        "incomplete_details":None if used == 5200 else {"reason":"max_output_tokens"},
                        "output":[{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Report ready."}]}],
                        "usage":{"input_tokens":93452,"output_tokens":used}}
            h.response_body = long_reply
            status, response = h.request({"model":MODEL,"input":[{"role":"user","content":"Summarize the review."}],
                                          "tools":[{"type":"namespace","name":"mcp__gamesprout_project",
                                                    "tools":[{"type":"function","name":"collaboration_request"}]}]})
            assert status == 200 and response["status"] == "completed", (kind, status, response)
            sent, = [r["body"] for r in h.records if r["path"].endswith("/responses")]
            assert read_facts(sent["input"][0])["output_directory"] == directory
            assert "output_directory" in sent["instructions"] and directory not in sent["instructions"]
            assert "@output/" not in sent["instructions"]
            if kind:
                assert "snapshot" in sent["instructions"]
            checked, = [e for e in h.events if e.get("kind") == "checked"]
            assert checked["effective"] == 1048576 and checked["reserve"] == sent["max_output_tokens"] == 16384
            receipt, = (h.root / "provider-usage.jsonl").read_bytes().splitlines()
            usage = json.loads(receipt)
            assert (usage["ticket"], usage["output"]) == (6 if kind else None, 5200)
            partial = {"type":"function_call","status":"incomplete","name":"edit_file","call_id":"no-release",
                       "arguments":'{"content":"private-payload'}
            for streaming in (False, True):
                h.response_body = {"status":"incomplete","incomplete_details":{"reason":"max_output_tokens"},
                                   "output":[partial],"usage":{"input_tokens":6500,"output_tokens":16384}}
                history = [{"role":"user","content":"Continue."},
                           {"type":"function_call","name":"edit_file","call_id":"prior","arguments":"{}"},
                           {"type":"function_call_output","call_id":"prior","output":"confirmed"}]
                before = len(h.records)
                status, error = h.request({"model":MODEL,"input":history,"stream":streaming})
                assert status == 400 and error["error"]["code"] == "max_output_tokens", error
                assert "no-release" not in str(error) and "private-payload" not in str(error)
                assert len(h.records) == before + 1 and h.records[-1]["body"]["max_output_tokens"] == 16384
                if not kind:
                    assert "已暂停" in error["error"]["message"] and "跳过已完成" in error["error"]["message"]
                    h.response_body = long_reply
                    before = len(h.records)
                    status, error = h.request({"model":MODEL,"input":history[:1],"max_output_tokens":1024,"stream":streaming})
                    assert status == 400 and "续写正文" in error["error"]["message"] and len(h.records) == before+1
                    h.response_body = {"status":"incomplete","incomplete_details":{"reason":"max_output_tokens"},
                                       "output":[partial],"usage":{"input_tokens":6500,"output_tokens":16384}}
            if not kind:
                # HTTP 200 has already started. The native terminal must still
                # be recognizable without exposing a single tool argument.
                h.text_first = True
                client = http.client.HTTPConnection(h.endpoint.hostname,h.endpoint.port,timeout=5)
                try:
                    before = len(h.records)
                    client.request("POST","/v1/responses",encode({"model":MODEL,"input":history,"stream":True}),
                                   {"thread-id":"small"})
                    response = client.getresponse()
                    body = response.read()
                    assert response.status == 200 and b"current progress" in body and b"response.incomplete" in body
                    assert b"max_output_tokens" in body and b"no-release" not in body and b"private-payload" not in body
                    assert len(h.records) == before + 1
                finally:
                    client.close()
    for chosen in (131072,1048576):
        with harness(guard, root / f"million-window-{chosen}", target=chosen, window=1048576) as h:
            status, body = h.request({"model":MODEL,"input":"Short fixture message."})
            assert status == 200 and any(e.get("effective")==chosen for e in h.events), (status,h.events)
            assert h.records[-1]["body"]["max_output_tokens"] == 16384
    with harness(guard, root / "routing-limits") as h:
        policy = json.loads(h.policy.read_bytes())
        for token,cap,cost,requested,expected in (("a",20000,9000,30000,9000), ("b",20000,0,24000,20000),
                                                   ("c",14000,15000,11000,11000), ("d",12000,15000,16000,12000)):
            spec = dict(base_url=ORIGIN, model=MODEL, api_key=h.api_key, context_window=131072,
                        max_output_tokens=cap, output_budget_tokens=cost)
            h.routes.replace({"op":"routes","routes":{token:spec}})
            policy["agents"]["component"].update(modelRoute=token, modelProfileId="same")
            h.policy.write_bytes(encode(policy))
            status, result = h.request({"model":MODEL,"input":"Fixture.","max_output_tokens":requested})
            assert status == 200, result
            checked = [e for e in h.events if e["kind"] == "checked"][-1]
            assert checked["reserve"] == h.records[-1]["body"]["max_output_tokens"] == expected
            for key in ("max_output_tokens","output_budget_tokens"):
                try:
                    h.routes.replace({"op":"routes","routes":{token:{**spec,key:spec[key]+1}}})
                except ValueError:
                    pass
                else:
                    raise AssertionError("Rebound an existing turn's output limit")
    with harness(guard, root / "usage-receipt") as h:
        h.response_body.update(status="incomplete", incomplete_details={"reason":"max_output_tokens"},
                               reasoning={"effort":"high"}, usage={"input_tokens":600,"output_tokens":128,
                               "input_tokens_details":{"cached_tokens":512},"output_tokens_details":{"reasoning_tokens":128}})
        status, _ = h.request({"model":MODEL,"input":"private-fixture-prompt","reasoning":{"effort":"none"},
                               "max_output_tokens":128})
        assert status == 400 and next(e for e in h.events if e["kind"] == "checked")["reserve"] == 128
        rows = (h.root / "provider-usage.jsonl").read_text(encoding="utf-8").splitlines()
        assert len(rows) == 1 and "private-fixture" not in rows[0] and h.api_key not in rows[0]
        row = json.loads(rows[0])
        assert (row["input"],row["cached"],row["output"],row["reasoning_tokens"]) == (600,512,128,128)
        assert (row["requested_effort"],row["response_effort"],row["status"],row["max_output_tokens"]) == ("none","high","incomplete",128)
    check_dispatch_replay(guard, root / "dispatch")
    receipt = "BEGIN-OBSERVATIONS\n" + "温度观测值 19.3 °C, sample accepted.\n" * 4500 + "END-OBSERVATIONS"
    assert len(receipt.encode("utf-8")) > 131072
    passages = [
        {"role": "user", "content": "中文首段。\n" + "这一段记录春季气温，保留原文次序。 " * 200 + "\n中文末段。"},
        {"role": "assistant", "content": "I have the temperature record. I will keep its ordering."},
        {"type": "function_call", "name": "read_file", "call_id": "spring-samples",
         "arguments": '{"path":"春季.csv"}'},
        {"type": "function_call_output", "call_id": "spring-samples", "output": receipt},
        {"role": "user", "content": "English start.\n" + "Read every line of the paired measurements. " * 200 + "\nEnglish end."},
    ]
    tools = [{"type": "function", "name": "read_file", "description": "Retrieve a season's measurements.",
              "parameters": {"type": "object", "properties": {"path": {"type": "string"}},
                             "required": ["path"], "additionalProperties": False}}]
    reasoning_part = {"type": "reasoning_text", "text": "About to read the synthetic measurement."}
    recorded = {"type": "reasoning", "id": "rs-fixture", "summary": [],
                "content": [reasoning_part, {"type": "text", "text": "Second part."}],
                "encrypted_content": "opaque-fixture-envelope",
                "internal_chat_message_metadata_passthrough": {"fixture": True}}
    opaque_only = {"type": "reasoning", "encrypted_content": "no-portable-text", "summary": []}
    notification = {"type": "function_call_output", "name": "gamesprout_collaboration_event",
                    "output": '{"fixture":"measurement received"}'}
    # Replay the native history after changing the session from a local model to DeepSeek.
    history = [passages[0], recorded, *passages[1:4], opaque_only, notification, passages[4]]
    payload = {"model": MODEL, "instructions": "Preserve all temperature samples, including 中文标点。",
               "input": history, "tools": tools, "max_output_tokens": 4096}
    with harness(guard, root) as h:
        status, response = h.request(payload)
        assert status == 200, (status, response, root)
        assert response == h.response_body, response
        urls = [r["logical_url"] for r in h.records]
        assert urls == ["https://api.deepseek.com" + FINE_PATH, ORIGIN + "/responses"], urls
        fine, inference = h.records
        assert all(r["auth_matches"] and r["authorization_count"] == 1 and r["api_key_count"] == 0 for r in h.records)
        forwarded = inference["body"]
        portable = {"type": "reasoning", "content": [reasoning_part, {"type": "reasoning_text", "text": "Second part."}]}
        expected = [passages[0], portable, *passages[1:4], notification, passages[4]]
        assert forwarded["instructions"] == payload["instructions"] and forwarded["input"][1:] == expected
        assert forwarded["tools"] == tools and forwarded["model"] == fine["body"]["model"] == MODEL
        message, = fine["body"]["messages"]
        assert message["role"] == "user" and json.loads(message["content"]) == forwarded
        checked, = (event for event in h.events if event["kind"] == "checked")
        assert checked["requestId"] and not checked["rejected"]
        assert (checked["countMode"], checked["estimateSource"]) == ("estimate", "service")
        assert checked["trimmed"] == checked["droppedPairs"] == 0 and checked["effective"] == 131072
        assert checked["reserve"] == forwarded["max_output_tokens"] == 4096
        assert fine["response"]["input_tokens"] < checked["input"] <= checked["effective"] - checked["reserve"] - 8
        usage, = (event for event in h.events if event["kind"] == "usage")
        assert usage["requestId"] == checked["requestId"] and (usage["input"], usage["output"]) == (40777, 13)


def check_dispatch_replay(guard, root):
    # The native host opens the inbox without inference. DeepSeek never issued its call_id.
    spec = importlib.util.spec_from_file_location("dispatch_guard", guard)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    project, actor, thread = "fixture", "component", "small"
    real_reasoning = {"type":"reasoning","content":[{"type":"reasoning_text","text":"Synthetic provider record."}]}
    real_call = {"type":"function_call","call_id":"provider-issued-id","name":"lookup_sample","arguments":"{}"}
    real_result = {"type":"function_call_output","call_id":"provider-issued-id","output":"sample 37"}
    with harness(guard, root) as h:
        for kind in ("execute", "review"):
            args = {"number":5}
            if kind == "review":
                args["delivery_version"] = 2
            event = {"kind":kind,"number":5,"revision":3,"event_id":"test-"+kind, "project":project,
                     "requester":actor if kind == "review" else "project-lead",
                     "responder":actor if kind == "execute" else "worker", "delivery_version":2}
            notification = {"type":"function_call_output","name":"gamesprout_collaboration_event","output":json.dumps(event)}
            _, raw = module.host_inbox_response(MODEL, [project,actor,thread,event["event_id"],3,args],
                                               ("mcp__gamesprout_project","collaboration_inbox"),args,False)
            call, = json.loads(raw)["output"]
            output = {"type":"function_call_output","call_id":call["call_id"],"output":[
                {"type":"input_text","text":"unique-inbox-evidence-"+kind}]}
            payload = {"model":MODEL,"reasoning":{"effort":"high"},"input":[
                {"role":"user","content":"Check the sample."},notification,call,output,real_reasoning,real_call,real_result]}
            status, body = h.request(payload)
            assert status == 200, body
            sent = h.records[-1]["body"]
            assert sent["reasoning"]["effort"] == "high"
            assert sent["input"][-3:] == [real_reasoning,real_call,real_result]
            assert call["call_id"] not in json.dumps(sent["input"]), "Host inbox sent as a provider tool call"
            assert not any(module.collaboration_event(i) for i in sent["input"]), "Orphaned tool output sent to provider"
            assert "unique-inbox-evidence-"+kind in json.dumps(sent["input"])
            assert any(i.get("role") == "user" and event["event_id"] in json.dumps(i) for i in sent["input"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guard", type=Path)
    parser.add_argument("scratch", type=Path)
    parser.add_argument("case", nargs="?", choices=("core", "boundaries"), default="core")
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix=args.case + "-", dir=args.scratch.resolve()))
    print(f"DeepSeek fine-count {args.case} evidence: {run}", flush=True)
    if args.case == "core":
        check_core(args.guard.resolve(), run)
    else:
        from DeepSeekFineCountBoundaries import check_boundaries
        check_boundaries(args.guard.resolve(), run)
