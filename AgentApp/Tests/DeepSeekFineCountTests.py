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

from BudgetRelayTests import workflow_summary, agent_facts, encode, read_facts, request, ticket_call_policy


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
            if getattr(state, "stream_events", None):
                events = state.stream_events(reply)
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
            connection = LoopbackConnection(url.netloc, timeout=timeout)
            if hasattr(state, "configure_transport"):
                state.configure_transport(connection)
            return connection

        stack.enter_context(patch.object(socket, "getaddrinfo", side_effect=resolve))
        for lookup in ("gethostbyname", "gethostbyname_ex", "gethostbyaddr"):
            stack.enter_context(patch.object(socket, lookup, side_effect=refuse_lookup))
        for method in ("connect", "connect_ex"):
            stack.enter_context(patch.object(socket.socket, method, restrict_connect(getattr(socket.socket, method))))
        stack.enter_context(patch.object(module, "connection", side_effect=mapped))
        relay.route = "/v1"
        relay.policy = state.root / "budget.json"
        facts = {**agent_facts("component", "fixture"), "agent_role": "component_lead", "session_id": "component"}
        if assigned:
            facts.update(isolated_work_order=True, isolated_executor=assigned == "execute")
            if facts["isolated_executor"]:
                facts["ticket_call_policy"] = ticket_call_policy()
            relay.ticket_context = lambda *args: ({"ticket":{"number":6,"revision":2,"kind":assigned,"phase":"running"},"workflow":workflow_summary(2,executing=assigned=="execute")}, {})
        published = min(window, target or window)
        reserve = min(published//4,16384 if origin == ORIGIN and published >= 65536 else 4096)
        relay.policy.write_bytes(encode({"version": 2, "agents": {"component": {"thread": "small", "project": "fixture",
                                        "target": target, "role": "component_lead", "pinnedContext": facts,
                                        "budgetPolicy":dict(window=published,reserve=reserve,margin=8)}},
                                        "executionPolicy": {"version": 1, "mode": "serial"},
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


def check_output_parts(guard, root, projection):
    path = "@output/策划案.html"
    base = {"path":path, "content":"<!DOCTYPE html><body>", "part":1, "final":False}
    def call(args):
        return {"type":"function_call","call_id":"write1",
                "name":"create_file","arguments":json.dumps(args)}
    def reply(*items):
        return {"status":"completed","output":list(items),"usage":{"input_tokens":117110,"output_tokens":2100}}
    tools = [
        {"name":"create_file","type":"function","parameters":{"type":"object",
         "properties":{"path":{"type":"string"},"content":{"type":"string"},"part":{},"final":{}},
         "required":["path","content","part","final"]}},
        {"name":"rea_inspect","type":"function","parameters":{"type":"object",
         "properties":{"path":{"type":"string"}}}}]
    history = [{"role":"user","content":"我要你出完整的策划案，用html格式。"}]
    for index in range(10):
        query = {"path":"demo.dll","view":"il","offset":index*10}
        history += [dict(call(query),name="rea_inspect",call_id=f"read{index}"),
                    {"type":"function_call_output","call_id":f"read{index}","output":'{"ok":true,"items":[]}'}]
    payload = {"model":"deepseek-flash","input":history,"tools":tools}
    with harness(guard, root / "protected-parts",model=payload["model"],target=0,window=1048576) as h:
        policy = json.loads(h.policy.read_bytes())
        facts = policy["agents"]["component"]["pinnedContext"]
        policy["agents"]["component"]["role"] = facts["agent_role"] = "project_lead"
        facts.update(output_only=True,output_writable=True,output_parts=True,output_directory="D:/exports",
                     output_filename="策划案.html",sandbox="read-only")
        h.policy.write_bytes(encode(policy))
        h.response_body = reply(call(base))
        status, result = h.request(payload)
        assert status == 200 and result == h.response_body, (status,result)
        sent = h.records[-1]["body"]
        published = {t["name"]:t for t in sent["tools"]}
        assert set(published) == {"create_file","rea_inspect"} and sent["parallel_tool_calls"] is False
        schema = published["create_file"]["parameters"]
        fields = schema["properties"]
        assert schema["required"] == ["path","content"] and fields["final"]["type"] == "boolean"
        assert fields["part"]["minimum"] == 1 and fields["part"]["maximum"] == 64
        assert not {"part","final"} & published["rea_inspect"]["parameters"]["properties"].keys()
        assert "next_part" in sent["instructions"] and "HTML" not in sent["instructions"]
        assert "策划案.html" not in sent["instructions"]
        for args in (dict(path=path,content="short"), dict(base,content="🐈"*16384),
                     dict(base,part=64,final=True,content="</body>")):
            projection.check_output_action(call(args), facts)
        for patch_args in ({"part":0},{"part":True},{"part":2.0},{"part":64},{"part":65,"final":True},
                           {"final":1},{"content":"🐈"*16384+"x"},{"content":"\ud800"},{"content":"\x00"},
                           {"content":""},{"content":"x\u0007"},{"content":True},{"path":"project/file"},{"path":"@output/nested/a.html"},
                           {"path":"@output/b.html"},{"root":"."},{"part":None},{"final":None}):
            args = dict(base,**patch_args)
            for key in patch_args:
                if args[key] is None:
                    del args[key]
            try:
                projection.check_output_action(call(args), facts)
            except projection.ToolSelectionError:
                continue
            raise AssertionError(("part accepted",patch_args.keys()))
        receipt = {"ok":True,"staged":True,"part":1,"next_part":2,"path":path}
        record = {"type":"function_call_output","call_id":"write1",
                  "output":[{"type":"input_text","text":json.dumps(receipt)}]}
        h.response_body = reply(call(dict(base,part=2,final=True,content="</body>")))
        status, result = h.request(dict(payload,input=history+[call(base),record]))
        assert status == 200 and result == h.response_body
        instructions = h.records[-1]["body"]["instructions"]
        # The section number belongs to the newest receipt. Inserting it into
        # the system prompt needlessly invalidates the entire shared prefix.
        assert instructions == sent["instructions"] and "策划案.html" not in instructions
        assert projection.staged_next_part(dict(payload,input=history+[call(base),record]), facts) == 2
        for untrusted in ([call(base),dict(record,call_id="wrong")], [dict(call(base),name="read_file"),record],
                          [call(base),record,record],[call(base),dict(record,output=json.dumps(dict(receipt,path="other")))],
                          [call(base),record,*history], [call(base),dict(record,output=json.dumps(dict(receipt,ok=False)))],
                          [call(base),dict(record,output=json.dumps(dict(receipt,next_part=42)))]):
            assert projection.staged_next_part(dict(payload,input=history+untrusted), facts) is None
        h.response_body = {"status":"incomplete","incomplete_details":{"reason":"max_output_tokens"},
                           "usage":{"input_tokens":117110,"output_tokens":16384,
                                    "output_tokens_details":{"reasoning_tokens":3854}},
                           "output":[{"type":"reasoning"}]}
        before = len(h.records)
        status, result = h.request(dict(payload,input=history+[call(base),record],stream=True))
        message = result["error"]["message"]
        assert status == 400 and result["error"]["code"] == "max_output_tokens" and len(h.records) == before+1
        assert all(s in message for s in ("16384","3854","推理","工具回执","分段","已暂停","跳过已完成"))
        assert "残缺调用" not in message and "未执行本次" not in message
        assert "未发布" in message and "第 1 段" in message
        before = len(h.records)
        status, result = h.request(payload)
        assert status == 400 and len(h.records) == before + 1
        assert "未发布" not in result["error"]["message"] and "工具回执" in result["error"]["message"]
        assert "续写正文" not in projection.ordinary_limit_hint(payload,h.response_body,facts)
        # The native tool catalog knows only the normal complete-file shape.
        # A full HTML brief may omit the filename and arrive again via "continue".
        facts.pop("output_filename")
        facts["output_parts_required"] = True
        h.policy.write_bytes(encode(policy))
        create = {"type":"function","name":"create_file","description":"Create a missing UTF-8 text file.",
                  "parameters":{"type":"object","additionalProperties":False,"required":["path","content"],
                                "properties":{"root":{"type":"string"},"path":{"type":"string"},
                                              "content":{"type":"string","description":"Complete file content."},
                                              "public_note":{"type":"string","maxLength":240}}}}
        command = {"type":"function","name":"export_command"}
        current = history + [{"role":"user","content":"刚出错了，你继续"}]
        native = dict(payload,input=current,tools=[create,command,tools[1]])
        h.response_body = reply(call(base))
        status, result = h.request(native)
        assert status == 200 and result == h.response_body, result
        sent = h.records[-1]["body"]
        assert "output_filename" not in read_facts(sent["input"][0])
        published = {t["name"]:t for _, t in projection.declared_functions(sent["tools"])}
        assert set(published) == {"create_file","rea_inspect"} and sent["parallel_tool_calls"] is False
        schema = published["create_file"]["parameters"]
        assert schema["required"] == ["path","part","final","content"]
        assert list(schema["properties"])[:4] == schema["required"] and "root" not in schema["properties"]
        content = schema["properties"]["content"]
        assert (content["minLength"],content["maxLength"]) == (1,32768)
        instructions = sent["instructions"]
        assert "export_command" not in instructions and "name.md" not in instructions and "Omit both" not in instructions
        assert all(t in instructions for t in ("part=1","final=false","next_part","output_path"))
        assert "HTML" not in instructions  # Presentation rules belong to the document planner.
        assert "Complete file content" not in str(published) and "neither" not in str(published)
        def accepted(batch, items):
            h.response_body = reply(*items)
            before = len(h.records)
            if batch["stream"]:
                client = http.client.HTTPConnection(h.endpoint.hostname,h.endpoint.port,timeout=5)
                try:
                    client.request("POST","/v1/responses",encode(batch),{"thread-id":"small"})
                    response = client.getresponse()
                    body = response.read()
                    assert response.status == 200, body
                    events = [json.loads(line[6:]) for line in body.splitlines()
                              if line.startswith(b"data: ") and line != b"data: [DONE]"]
                    assert [e["item"] for e in events if e["type"] == "response.output_item.done"] == items
                    assert events[-1]["type"] == "response.completed" and events[-1]["response"] == h.response_body
                finally:
                    client.close()
            else:
                status, result = h.request(batch)
                assert status == 200 and result == h.response_body, result
            assert len(h.records) == before+1 and h.records[-1]["body"]["parallel_tool_calls"] is False

        # The emoji costs two UTF-16 units. At 32769 units this document still has
        # only 32768 code points, so a code-point-only length check would accept it.
        def html(units):
            prefix = ('<!DOCTYPE html><html lang="zh"><head><meta charset="utf-8">'
                      '<style>body{color:#123}p{line-height:1.6}</style></head><body><p>🌱策划案')
            suffix = '</p></body></html>'
            padding = units - len((prefix+suffix).encode("utf-16-le"))//2
            return prefix + "章"*padding + suffix

        reads = history[1::2]
        for stream in (False,True):
            for units in (4097,32768):
                accepted(dict(native,stream=stream), [call(dict(base,content=html(units),final=True))])
            accepted(dict(native,stream=stream), [call(dict(base,content=html(32768)))])
            for bad in (html(32769),html(4097)+"\x00",html(4097)+"\x07"):
                h.response_body = reply(call(dict(base,content=bad,final=True)))
                before = len(h.records)
                status, error = h.request(dict(native,stream=stream))
                assert status == 400 and "error" in error and len(h.records) == before+1, (status,error)
                assert "DOCTYPE" not in str(error)
            # Some providers group independent inspections even when parallel calls are disabled.
            for start, end in ((0,1),(1,4),(4,10)):
                batch = dict(native,input=history[:1+2*start],stream=stream,parallel_tool_calls=False)
                accepted(batch, reads[start:end])
            write = call(base)
            another = dict(call(dict(base,part=2,final=True)),call_id="write2")
            duplicate = dict(reads[0],call_id="repeat")
            invalid = dict(reads[1],arguments=json.dumps({"path":"../outside.dll","view":"il"}))
            for rejected in ([reads[0],write], [write,another], [reads[0],duplicate], reads[:9], [reads[0],invalid]):
                h.response_body = reply(*rejected)
                before = len(h.records)
                status, error = h.request(dict(native,input=history[:1],stream=stream,parallel_tool_calls=False))
                assert status == 400 and "error" in error and len(h.records) == before+1, (status,error)
                assert all(s not in str(error) for s in ("DOCTYPE","demo.dll","outside.dll","call_id"))
        h.response_body = reply(dict(call(dict(base,part=2,final=True,content="</body>")),call_id="write2"))
        status, result = h.request(dict(native,input=current+[call(base),record]))
        assert status == 200 and result == h.response_body and h.records[-1]["body"]["instructions"] == instructions
        answer = {"type":"message","role":"assistant","content":[{"type":"output_text","text":"Saved."}]}
        for allowed in (dict(call({"path":"demo.dll","view":"il"}),name="rea_inspect"),
                        call(dict(base,content="<html></html>",final=True)), answer):
            h.response_body = reply(allowed)
            status, result = h.request(native)
            assert status == 200 and result == h.response_body, result
        for blocked in (call({"path":path,"content":"one-shot"}),
                        dict(call({"path":"plan.html","command":"echo demo"}),name="export_command")):
            h.response_body = reply(blocked)
            before = len(h.records)
            status, result = h.request(dict(native,stream=True))
            assert status == 400 and len(h.records) == before+1 and "one-shot" not in str(result), result
        hint = projection.ordinary_limit_hint(native,reply(answer),facts)
        assert "第 1 段" in hint and "续写正文" not in hint
        hint = projection.ordinary_limit_hint(dict(native,input=current+[call(base),record]),reply(answer),facts)
        assert "未发布" in hint and "保存在本机" in hint and "从第 1 段" not in hint and "工具回执" in hint
        for flag in (False,1):
            menu = json.loads(json.dumps(native))
            projection.bind_ordinary_guard(menu,dict(facts,output_parts_required=flag))
            ordinary = {t["name"]:t for _,t in projection.declared_functions(menu["tools"])}
            assert "export_command" in ordinary and ordinary["create_file"]["parameters"]["required"] == ["path","content"]
        # Optional sections use the same wire protocol on both export and project turns.
        facts.pop("output_parts_required")
        for protected, sandbox in ((True,"read-only"),(False,"workspace-write"),(False,"danger-full-access")):
            facts.update(output_only=protected, sandbox=sandbox)
            h.policy.write_bytes(encode(policy))
            for stream in (False, True):
                request = dict(native, stream=stream, parallel_tool_calls=False)
                accepted(request, [call(dict(base,content=html(32768),final=True))])
                forwarded = h.records[-1]["body"]
                tools_now = {t["name"]:t for _,t in projection.declared_functions(forwarded["tools"])}
                fields = tools_now["create_file"]["parameters"]
                assert fields["required"] == ["path","content"]
                assert {"part","final"} <= fields["properties"].keys()
                assert ("root" in fields["properties"]) != protected
                assert "next_part" in forwarded["instructions"]
                assert "Ignore earlier staging" not in forwarded["instructions"]
                for invalid in (dict(base,content=html(32769)), dict(base,path="src/Test.txt"),
                                dict(base,path="@output/nested/x.txt"), dict(base,root=".")):
                    h.response_body = reply(call(invalid))
                    before = len(h.records)
                    status, error = h.request(request)
                    assert status == 400 and "error" in error and len(h.records) == before+1, (status,error)
                if not protected:
                    accepted(request, [call(dict(path="src/notes.txt",content="one ordinary file"))])
                    accepted(request, [call(dict(path="@output/existing/path.txt",content="single"))])
                    # A partial file must not race another command or a later part.
                    h.response_body = reply(call(base), dict(call(dict(base,part=2,final=True)),call_id="write2"))
                    before = len(h.records)
                    status, error = h.request(request)
                    assert status == 400 and "error" in error and len(h.records) == before+1, (status,error)
        for protected, enabled, writable in ((True,False,True),(False,False,True),(True,True,False),(False,True,False)):
            facts.update(output_only=protected,output_parts=enabled,output_writable=writable,sandbox="workspace-write")
            h.policy.write_bytes(encode(policy))
            h.response_body = reply(call(dict(base,path=path if protected else "src/test")))
            status, result = h.request(payload)
            assert status == 400 and "DOCTYPE" not in str(result), (status,result)
            sent = h.records[-1]["body"]
            assert "next_part" not in sent["instructions"]
            for _, tool in projection.declared_functions(sent["tools"]):
                params = tool["parameters"]
                assert not {"part","final"} & (set(params.get("required",[])) | params["properties"].keys())


def check_core(guard, root):
    spec = importlib.util.spec_from_file_location("ticket_projection_guard", guard)
    projection = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(projection)
    check_output_parts(guard, root, projection)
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
    for capacity,reserve,requested,expected in ((131072,16384,None,16384),(131072,16384,2048,2048),
            (131072,4096,None,4096),(8192,16384,None,2048),(8192,8000,10000,2048)):
        limits = projection.budget_policy(dict(budgetPolicy=dict(window=131072,reserve=reserve,margin=8)))
        assert projection.request_limits(limits,capacity,requested) == (capacity,expected,capacity-expected-8)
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
                                          "tools":[{"type":"function","name":"collaboration_request"}]})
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
            policy["agents"]["component"].update(modelRoute=token, modelProfileId="same",
                budgetPolicy=dict(window=131072,reserve=min(cap,cost or cap),margin=8))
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
        assert checked["effective"] == 131072 and checked["inputLimit"] == 131072 - checked["reserve"] - 8
        assert forwarded["input"][5]["output"] == receipt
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
                                               ("","collaboration_inbox"),args,False)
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
