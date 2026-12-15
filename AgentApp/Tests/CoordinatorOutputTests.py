"""Verify which upstream Responses items actually reach a project coordinator's HTTP client."""
import http.client
import importlib.util
import itertools
import json
import select
import sys
import tempfile
import threading
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
from urllib.parse import urlsplit

from BudgetRelayTests import agent_facts, encode


class Upstream(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == "/v1/responses"
        self.server.received = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if hasattr(self.server,"planned"):
            self.server.attempts.append(self.server.received)
            if not self.server.planned:
                self.send_error(503, "Unexpected extra upstream request")
                return
            mime, body = self.server.planned.pop(0)
        else:
            mime, body = self.server.reply
        self.send_response(getattr(self.server,"response_code",200))
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        pause = getattr(self.server,"pause_after",None)
        if pause:
            offset, prefix_sent, send_tail = pause
            self.wfile.write(body[:offset])
            self.wfile.flush()
            prefix_sent.set()
            assert send_tail.wait(4)
            self.wfile.write(body[offset:])
            return
        hold = getattr(self.server,"hold",None)
        if hold:
            self.wfile.write(body[:32])
            self.wfile.flush()
            hold[0].set()
            ready,_,_ = select.select([self.connection],[],[],4)
            if ready and not self.connection.recv(1):
                hold[1].set()
                return
            self.wfile.write(body[32:])
        else:
            self.wfile.write(body)


@contextmanager
def running(server):
    worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": .05})
    worker.start()
    try:
        yield
    finally:
        server.shutdown()
        worker.join()


def event(record, multiline=False):
    data = json.dumps(record, indent=2 if multiline else None).encode()
    return b"".join(b"data: " + line + b"\r\n" for line in data.splitlines()) + b"\r\n"


def verify(relay, backend):
    ns = "mcp__gamesprout_project"
    dispatch = "collaboration_request"
    inbox = f"{ns}__collaboration_inbox"
    tools = [{"type": "namespace", "name": ns, "tools": [{"type": "function", "name": dispatch}]},
             {"type": "function", "name": inbox}]
    text = {"type": "message", "role": "assistant", "content": [{"type": "output_text", "text": "Waiting for delivery."}]}
    calls = [{"type": "function_call", "namespace": ns, "name": dispatch, "arguments": "{}", "call_id": "registered"},
             {"type": "function_call", "name": inbox, "arguments": "{}", "call_id": "registered-flat"}]

    def post(output, stream, allowed, only_completed=False, in_progress=None):
        result = {"status": "completed", "output": output}
        if stream:
            body = b": heartbeat\r\n\r\n"
            if in_progress is not None:
                body += event({"type": "response.in_progress",
                               "response": {"status": "in_progress", "output": in_progress}})
            if not only_completed:
                for item in output:
                    for name in ("response.output_item.added", "response.output_item.done"):
                        body += event({"type": name, "item": item}, multiline=True)
            body += event({"type": "response.completed", "response": result}, multiline=True) + b"data: [DONE]\r\n\r\n"
        else:
            body = encode(result)
        backend.reply = ("text/event-stream" if stream else "application/json", body)
        client = http.client.HTTPConnection("127.0.0.1", relay.server_port, timeout=5)
        try:
            client.request("POST", "/private/v1/responses", encode({"model": "local", "input": "Deliver the task",
                           "tools": [*tools,{"type":"function","name":ns+"__run_project_command"},
                                     {"type":"function","name":ns+"__read_file"}],
                           "stream": stream}), {"Content-Type": "application/json", "thread-id": "thread"})
            response = client.getresponse()
            received = response.read()
        finally:
            client.close()
        assert backend.received["tools"] == tools, backend.received
        if allowed:
            assert response.status == 200 and received == body, (output, received)
        elif stream:
            assert response.status == 200 and b"response.failed" in received and b"invalid_tool_call" in received, received
            assert b"forbidden-marker" not in received and b"response.completed" not in received, received
        else:
            assert response.status == 502 and json.loads(received)["error"]["message"], received
            assert b"forbidden-marker" not in received, received

    forbidden = [
        {"type": "function_call", "namespace": "functions", "name": "exec_command"},
        {"type": "function_call", "namespace": ns, "name": "run_project_command", "arguments": "{}"},
        {"type": "local_shell_call", "action": {"type": "exec", "command": ["noop"]}},
        {"type": "custom_tool_call", "name": "apply_patch", "input": ""},
        {"type": "function_call_output", "name": "gamesprout_collaboration_event", "output": "{}"},
        {"type": "function_call", "namespace": ns, "name": "unregistered_function"},
        {"type":"function_call","name":ns+"::ticket_read_file","call_id":"stale","arguments":'{"path":"x"}'},
        {"type": "function_call", "name": dispatch},  # registered only within the project namespace
        {"type": "function_call", "namespace": "unrelated", "name": dispatch},
    ]
    for stream in (False, True):
        post([text], stream, True)
        post(calls, stream, True)
        for item in forbidden:
            # A wire sentinel also detects forwarding the beginning of a multi-line
            # event before its tool identity has been verified.
            post([{**item, "id": "forbidden-marker"}], stream, False)
        post([{**calls[0], "status": "incomplete"}], stream, False, only_completed=True)
    post([text, {**forbidden[0], "id": "forbidden-marker"}], True, False, only_completed=True)
    partial = {**calls[1], "status": "in_progress", "arguments": "{"}
    post([calls[1]], True, True, in_progress=[partial])
    post([partial], True, False, only_completed=True, in_progress=[partial])
    post([calls[1]], True, False, in_progress=[{**forbidden[0], "id": "forbidden-marker"}])


def main():
    sys.path.insert(0, str(Path(sys.argv[1]).resolve().parent))
    spec = importlib.util.spec_from_file_location("budget_guard", sys.argv[1])
    guard = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(guard)
    from ticket_context import digest, receipt_header, lookup_control
    from ReaInspection import PAIRED_VIEWS, inspection_views
    with tempfile.TemporaryDirectory() as scratch:
        repeated = []
        for i in range(4):
            identity = ["thread","turn",str(i)]
            path = Path(scratch, digest("\0".join(identity).encode()) + ".json")
            args = {"path":"src/Calculator.dll","view":"types"}
            result = dict(args, ok=True, items=["Calculator"], cache_hit=i>0)
            path.write_bytes(encode(dict(thread="thread", turn="turn", id=str(i), status="completed",
                name="rea_inspect", args=args, output=json.dumps(result))))
            repeated.append(receipt_header(path, i))
        assert len({r["observation"] for r in repeated}) == 1
        assert lookup_control(repeated, (), "turn")["stage"] == "checkpoint"
    views = inspection_views()
    assert set(guard.INSPECTION_VIEWS) == views, views.symmetric_difference(guard.INSPECTION_VIEWS)
    for view in views:
        args = {"view":view}
        if view not in ("catalog", "inventory", "inspect_analysis_settings"):
            args["path"] = "src/old.bin"
        if view in PAIRED_VIEWS:
            args["other"] = "src/new.bin"
        guard.check_inspection_arguments(args)
    with tempfile.TemporaryDirectory() as temporary, ThreadingHTTPServer(("127.0.0.1", 0), Upstream) as backend, \
            ThreadingHTTPServer(("127.0.0.1", 0), guard.Handler) as relay:
        lead = {**agent_facts("lead", "project"), "agent_role": "project_lead", "session_id": "lead",
                "project_commands": True}
        relay.route = "/private/v1"
        relay.upstream = urlsplit(f"http://127.0.0.1:{backend.server_port}/v1")
        relay.policy = Path(temporary, "sessions.json")
        relay.policy.write_bytes(encode({
            "agents": {"lead": {"target": 0, "project": "project", "thread": "thread", "pinnedContext": lead}},
            "projectSessions": {"project": [{"id": "lead"}, {"id": "component"}]},
        }))
        relay.admission = guard.LocalAdmission()
        # The isolated fixture also exercises opaque tool history. Supply a
        # deterministic input counter just as a counted Responses endpoint does.
        relay.counter = SimpleNamespace(local=False, deepseek=False, count=lambda body, auth: len(encode(body)))
        # The in-process relay has no desktop reader draining its event pipe.
        # Avoid blocking a request thread on CTest's stdout while keeping
        # the targeted event assertions in verify_governed.
        with patch.object(guard,"event",lambda **fields: None), running(backend), running(relay):
            verify(relay, backend)
            verify_isolation(relay, backend)
            verify_exports(relay, backend)
            verify_governed(relay, backend, guard)
        print("PASS: coordinator, isolated work, protected export and ordinary project JSON/SSE menus")


def verify_isolation(relay, backend):
    schema = lambda name: {"type": "function", "name": name}
    ns = "mcp__gamesprout_project"
    workspace = ["run_isolated_command", "ticket_list_directory", "ticket_find_files", "ticket_search_text",
                 "ticket_read_file", "ticket_create_file", "ticket_apply_patch", "ticket_get_changes", "ticket_build"]
    workspace_definitions = [schema(name) for name in workspace]
    definitions = [{"type":"namespace", "name":ns, "tools":[*workspace_definitions,schema("delegate_tasks"),schema("collaboration_inbox"),
                                                              schema("run_project_command")]},
                   {"type":"function","name":"exec_command"}, {"type":"custom","name":"apply_patch"}]
    registry = json.loads(relay.policy.read_bytes())
    component = {**agent_facts("component","project"),"session_id":"component","agent_role":"component_lead",
                 "project_commands":True}
    registry["agents"]["component"] = {"target":0,"project":"project","thread":"child"}
    for isolated, executor in ((True, True), (True, False), (False, False)):
        registry["agents"]["component"]["pinnedContext"] = {**component,"isolated_work_order":isolated,"isolated_executor":executor}
        relay.policy.write_bytes(encode(registry))
        probes = [(ns, name, executor, 200) for name in workspace] if isolated else [("","exec_command",False,200)]
        probes.append((ns,"run_project_command",not isolated,200))
        if isolated:
            probes += [("","exec_command",False,200), (ns,"delegate_tasks",False,201),
                       (ns,"ticket_create_file",executor,201), (ns,"ticket_apply_patch",executor,201)]
        for namespace, tool, allowed, status in probes:
            backend.response_code = status
            output = {"type":"function_call","name":tool,"namespace":namespace,"call_id":"id","arguments":"{}"}
            if tool == "run_project_command":
                output["arguments"] = '{"command":"pwd"}'
            body = encode({"status":"completed","output":[output]})
            backend.reply = ("application/json",body)
            client = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
            try:
                client.request("POST","/private/v1/responses",encode({"model":"local","input":"work","tools":definitions,
                                                                     "parallel_tool_calls":True}),
                               {"Content-Type":"application/json","thread-id":"child"})
                response = client.getresponse()
                result = response.read()
            finally:
                client.close()
            advertised = backend.received["tools"]
            if isolated:
                expected = workspace_definitions if executor else []
                assert advertised == [{"type":"namespace","name":ns,"tools":[*expected,schema("collaboration_inbox")]}], advertised
            else:
                assert "exec_command" not in str(advertised) and all(name not in str(advertised) for name in workspace)
                assert "run_project_command" in str(advertised)
            assert (response.status == status and result == body) if allowed else response.status >= 400, result


def verify_exports(relay, backend):
    ns = "mcp__gamesprout_project"
    registry = json.loads(relay.policy.read_bytes())
    actor = registry["agents"]["component"]
    normal = actor["pinnedContext"]
    readers = {"read_file","search_text","list_directory","rea_inspect"}
    publishers = {"create_file","export_command"}
    forbidden = ("edit_file","exec_command","local_shell","shell","shell_command","write_stdin",
                 "apply_patch","delegate_tasks","spawn_agent","collaboration_request","run_isolated_command","run_project_command")
    def fn(name):
        return {"type":"function","name":name}
    group = {"type":"namespace","name":ns,"tools":[fn(n) for n in sorted(readers | publishers | set(forbidden))]}
    tools = [group,fn("exec_command"),{"type":"local_shell"},{"type":"custom","name":"apply_patch"},
             {"type":"namespace","name":"other","tools":[fn("export_command")]}]
    def call(name, **args):
        return {"type":"function_call","name":name,"namespace":ns,"call_id":"export-marker",
                "status":"completed","arguments":json.dumps(args)}
    def read_events(item):
        return [{"type":"response.output_item.added","item":dict(item,status="in_progress",arguments="")},
                {"type":"response.function_call_arguments.delta","item_id":item["id"],"delta":item["arguments"]},
                {"type":"response.function_call_arguments.done","item_id":item["id"],"arguments":item["arguments"]}]
    def send(items, stream=False, *, prefix=b"", fail=False, definitions=tools, corrected=None, **extra):
        relay.policy.write_bytes(encode(registry))
        result = {"status":"completed","output":items}
        if stream:
            body = prefix + b"".join(event({"type":"response.output_item.done","item":item}) for item in items)
            body += event({"type":"response.completed","response":result}) + b"data: [DONE]\n\n"
        else:
            body = encode(result)
        backend.planned = [("text/event-stream" if stream else "application/json",body)]
        backend.response_code, backend.attempts = 200, []
        history = [{"role":"user","content":"Export the report."},
                   {"type":"additional_tools","tools":tools},{"type":"tool_search_output","tools":tools}]
        payload = {"input":history,"tools":definitions,"parallel_tool_calls":True,"stream":stream,**extra}
        c = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
        try:
            c.request("POST",relay.route+"/responses",encode(payload),{"thread-id":"child"})
            r = c.getresponse()
            received = r.read()
        finally:
            c.close()
        assert len(backend.attempts)==1
        if fail:
            assert r.status == 400 and b"export-marker" not in received and b"output_item" not in received, received
        elif corrected is not None:
            assert r.status == 200, (r.status, received)
            expected = dict(result,output=[corrected])
            if stream:
                lines = [line[5:].strip() for line in received.splitlines() if line.startswith(b"data:")]
                assert lines.pop() == b"[DONE]", received
                assert list(map(json.loads,lines)) == [*read_events(corrected),
                    {"type":"response.output_item.done","item":corrected},
                    {"type":"response.completed","response":expected}], received
            else:
                assert json.loads(received) == expected, received
        else:
            assert r.status == 200 and received == body, (r.status, received)
        return backend.received

    actor["pinnedContext"] = dict(normal, output_only=True, output_writable=True, native_commands=True, project_commands=True,
                                  output_directory="D:/exports",output_filename="清单.txt",sandbox="read-only")
    # A resumed sole owner's conversation can contain a previous ticket's read spelling.
    # The only valid target is this turn's single registered read_file in the same root.
    owner = dict(actor["pinnedContext"],agent_role="project_lead",relative_directories=["."],workspace_roots=["/project"])
    member = {"id":owner["agent_id"],"role":"project_main","relative_directories":["."]}
    original = dict(call("ticket_read_file",path="src/demo.txt",start_line=2,line_count=10),id="fc-read")
    flat = dict(original,name=ns+"::ticket_read_file")
    del flat["namespace"]
    corrected = dict(original,name="read_file")
    with patch.dict(registry["projectSessions"],project=[member]), patch.dict(actor,pinnedContext=owner):
        for output_only in (False,True):
            owner.update(output_only=output_only,sandbox="read-only" if output_only else "workspace-write")
            write_path = "@output/清单.txt" if output_only else "src/demo.txt"
            for stream in (False,True):
                for stale in (flat,original):
                    prefix = b"".join(map(event,read_events(stale)))
                    sent = send([stale],stream,prefix=prefix,corrected=corrected)
                    assert [(g["name"],t["name"]) for g in sent["tools"] for t in g["tools"]
                            if t["name"].endswith("read_file")] == [(ns,"read_file")]
                for name, args in (("list_directory",{"path":".","offset":0}),
                                   ("search_text",{"query":ns+"::ticket_read_file","limit":5})):
                    stale = dict(call("ticket_"+name,**args),id="fc-query")
                    send([stale],stream,prefix=b"".join(map(event,read_events(stale))),
                         corrected=dict(stale,name=name))
                for denied in (dict(original,namespace="other"),call("ticket_read_file",path="demo",root="."),
                               call("ticket_read_file",path="../elsewhere"),call("ticket_read_file",path="@output/report"),
                               call("ticket_create_file",path=write_path,content="x")):
                    send([denied],stream,fail=True)
                send([original],stream,fail=True,definitions=[group,fn(ns+"__read_file")])
                send([original],stream,fail=True,tool_choice="none")
                send([original],stream,fail=True,tool_choice=dict(fn("list_directory"),namespace=ns))
                with patch.dict(owner, workspace_roots=["/project","/extra"], workspace_labels=[".","/extra"]):
                    send([original],stream,fail=True)
                    reader = dict(fn("read_file"), parameters={"properties":{"root":{"type":"string"}}})
                    explicit = call("read_file", root="/extra", path="src/demo.txt")
                    forwarded = send([explicit], stream, definitions=[dict(group, tools=[reader])])
                    schema = forwarded["tools"][0]["tools"][0]["parameters"]["properties"]["root"]
                    assert schema["enum"] == [".","/extra"], schema
                with patch.dict(owner,relative_directories=["src"]):
                    send([original],stream,fail=True)
            # Never hide a change in the original tool identity by correcting both names.
            prefix = b"".join(map(event,read_events(original)))
            send([flat],True,prefix=prefix,fail=True)
            send([corrected],True,prefix=prefix,fail=True)
    cli = call("export_command",path="清单.txt",command="printf sample")
    document = call("create_file",path="@output/清单.txt",content="sample")
    files = [f"src/file-{i}.txt" for i in range(64)]
    for stream in (True, False):
        for inputs in ([], ["."], ["src/name with spaces.txt"], files):
            send([call("export_command",path="清单.txt",command="printf sample",inputs=inputs)],stream)
        for inputs in ("file", [1], [""], ["../outside"], ["/outside"], ["C:/outside"],
                       ["src/../other"], ["src/file","src/file"], [".","src/file"], [*files,"extra"]):
            send([call("export_command",path="清单.txt",command="ignored",inputs=inputs)],stream,fail=True)
        for name in forbidden:
            send([call(name)],stream,fail=True)
        for invalid in ({"type":"custom_tool_call","name":"apply_patch","input":"export-marker"},
                        {"type":"local_shell_call","action":{"type":"exec","command":["export-marker"]}},
                        dict(cli,namespace="other"),call("export_command",path="@output/清单.txt",command="ignored"),
                        call("export_command",path="../清单.txt",command="ignored"),
                        call("export_command",path="清单.txt",command="ignored",root="."),
                        call("export_command",path="清单.txt",command="ignored",public_note="ignored"),
                        call("export_command",path="other.txt",command="ignored"),
                        call("create_file",path="清单.txt",content="ignored"),
                        call("create_file",path="@output/other.txt",content="ignored"),
                        call("create_file",path="@output/清单.txt",root=".",content="ignored")):
            send([invalid],stream,fail=True)
        send([cli,dict(document,call_id="second")],stream,fail=True)
        send([cli],stream,fail=True,tool_choice="none")
        for valid in (document,cli,call("read_file",path="sample")):
            sent = send([valid],stream)
            group_sent, = sent["tools"]
            assert {t["name"] for t in group_sent["tools"]} == readers | publishers
            schemas = {t["name"]:t["parameters"] for t in group_sent["tools"] if t["name"] in publishers}
            command = schemas["export_command"]
            assert set(command["required"]) == {"path","command"} and "root" not in schemas["create_file"]["properties"]
            assert set(command["properties"]) == {"path","command","inputs"}
            inputs = command["properties"]["inputs"]
            assert inputs["type"] == "array" and inputs["items"]["type"] == "string" and inputs["maxItems"] == 64
            assert not sent["parallel_tool_calls"] and all(item.get("tools",[]) == [] for item in sent["input"])
            assert "output_filename" in sent["instructions"] and "清单.txt" not in sent["instructions"]
            assert "stdout" in sent["instructions"] and "/workspace" in sent["instructions"]
    # Even a valid first event must not be sent before a later forged native call is detected.
    prefix = event({"type":"response.output_item.done","item":cli},multiline=True)
    send([call("exec_command")],True,prefix=prefix,fail=True)
    send([cli],True,prefix=event({"type":"response.in_progress","response":{"output":[call("shell")]}}),fail=True)
    send([],True,prefix=event({"type":"response.custom_tool_call_input.delta","delta":"export-marker"}),fail=True)
    send([call("shell")],True,prefix=event({"type":"response.output_text.delta","delta":"export-marker"}),fail=True)
    facts = actor["pinnedContext"]
    facts.update(output_directory="D:/project/Common",output_filename="报告.md")
    send([call("create_file",path="@output/报告.md",content="report")],True)
    facts.pop("output_filename")
    facts["output_directory"] = "D:/exports"
    send([call("export_command",path="摘要.txt",command="printf sample")])
    send([call("export_command",path="nested/摘要.txt",command="ignored")],fail=True)
    send([call("create_file",path="@output/nested/摘要.txt",content="ignored")],fail=True)
    send([call("create_file",path="@output/../outside",content="x")],fail=True)
    facts["output_writable"] = False
    for item in (cli,document):
        sent = send([item],True,fail=True)
        assert {t["name"] for t in sent["tools"][0]["tools"]} == readers
        assert "@output/" not in sent["instructions"] and "create_file" not in sent["instructions"]
    facts.update(output_only=False,output_writable=True,native_commands=False,project_commands=False,sandbox="workspace-write")
    project = readers | publishers | {"edit_file","delegate_tasks","collaboration_request"}
    for stream in (False,True):
        for denied in (dict(call("exec_command"),namespace=""),call("shell_command"),call("write_stdin"),
                       {"type":"local_shell_call","action":{"type":"exec","command":["export-marker"]}},
                       {"type":"custom_tool_call","name":"apply_patch","input":"export-marker"}):
            sent = send([denied],stream,fail=True)
            assert {t["name"] for t in sent["tools"][0]["tools"]} == project and len(sent["tools"]) == 1
            assert "export_command" in sent["instructions"] and all(not i.get("tools") for i in sent["input"])
        for valid in (call("create_file",path="src/demo",content="example"),call("edit_file",path="src/demo"),
                      call("collaboration_request",action="create"),call("delegate_tasks"),cli,
                      call("rea_inspect",path="sample.txt",limit=100),call("rea_inspect",path="sample.txt",limit=False),
                      call("rea_inspect",view="catalog"),call("rea_inspect",view="inventory",query="managed"),
                      call("rea_inspect",path="a.dll",view="compare",other="b.dll"),
                      call("rea_inspect",path="a.dll",view="inspect_managed_artifact"),
                      call("rea_inspect",path="a.dll",view="compare_managed_members",other="b.dll"),
                      call("rea_inspect",path="demo.dll",view="il",query="Calculator"),
                      call("rea_inspect",path="demo.dll",view="il",method="0x06000002",offset=4,limit=20)):
            send([valid],stream)
        send([call("rea_inspect",path="demo.dll",view="il",command="ignored")],stream,fail=True)
        send([call("rea_inspect",path="../outside",limit=100)],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare",other="../outside")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare",other="D:/other.dll")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare_artifacts",other="../outside")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare_managed_members")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="inspect_wasm_artifact")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="catalog")],stream,fail=True)
        send([call("read_file",path="a"),dict(call("read_file",path="b"),call_id="second")],stream)
    # Project chat text must arrive while the upstream is paused. Once the first
    # tool starts, neither that tool nor any later event is safe until completion.
    visible = (event({"type":"response.created","response":{"id":"resp","status":"in_progress","output":[],
                                                            "tools":[fn("private-marker")]}})
               + event({"type":"response.output_item.added","item":{"id":"msg","type":"message",
                        "role":"assistant","status":"in_progress","content":[]}})
               + event({"type":"response.content_part.added","part":{"type":"output_text","text":"","annotations":[]}})
               + event({"type":"response.output_text.delta","delta":"visible now","item_id":"msg","logprobs":[]}))
    read = call("read_file",path="demo")
    first = event({"type":"response.output_item.done","item":read})
    later = event({"type":"response.output_text.delta","delta":"held until verified"})
    forged = dict(call("exec_command"),call_id="forged-call",namespace="")
    for outcome in ("denied","cut","valid"):
        items = [read,forged] if outcome == "denied" else [read]
        tail = later
        if outcome == "denied":
            tail += event({"type":"response.output_item.done","item":forged})
        if outcome != "cut":
            tail += event({"type":"response.completed","response":{"status":"completed","output":items}})
        prefix_sent, send_tail = threading.Event(), threading.Event()
        backend.pause_after = len(visible + first),prefix_sent,send_tail
        backend.planned, backend.attempts = [("text/event-stream",visible + first + tail)],[]
        c = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
        try:
            c.request("POST",relay.route+"/responses",encode({"input":"chat","tools":tools,"stream":True}),
                      {"thread-id":"child"})
            assert prefix_sent.wait(2)
            assert select.select([c.sock],[],[],1)[0], "Project text was buffered behind a tool"
            r = c.getresponse()
            assert r.status == 200
            for kind in ("response.created","response.output_item.added","response.content_part.added","response.output_text.delta"):
                line = r.readline()
                assert b"private-marker" not in line and b"export-marker" not in line
                record = json.loads(line[5:])
                assert record["type"] == kind and not r.readline().strip()
            assert record["delta"] == "visible now"
            send_tail.set()
            body = r.read()
            assert b"HTTP/" not in body and len(backend.attempts) == 1
            if outcome == "valid":
                assert body == first + tail
            else:
                line, = body.strip().splitlines()
                failed = json.loads(line[5:])
                assert failed["type"] == "response.failed" and failed["response"]["status"] == "failed"
                assert failed["response"]["error"]["code"] == ("tool_unavailable" if outcome == "denied" else "incomplete_response")
                assert not any(marker in body for marker in (b"export-marker",b"held until",b"forged-call",b"exec_command"))
        finally:
            send_tail.set()
            c.close()
            del backend.pause_after
    send([read],True,prefix=event({"type":"response.output_text.delta","delta":"spoof","item":forged}),fail=True)
    facts["output_writable"] = False
    send([cli],fail=True)
    send([document],fail=True)
    send([call("create_file",path="src/demo",content="example")])
    facts["output_writable"] = True
    # A native permission from an old context, cached declaration or model response
    # must never reopen a host shell. Only the authenticated managed tool may run.
    managed = call("run_project_command",command="printf smoke",cwd=".")
    for stream in (False,True):
        for native in (True,False,None):
            facts.pop("native_commands",None)
            if native is not None:
                facts["native_commands"] = native
            for permission in (True,False,None,"true"):
                facts.pop("project_commands",None)
                if permission is not None:
                    facts["project_commands"] = permission
                ordinary = send([managed],stream,fail=permission is not True)
                advertised, = ordinary["tools"]
                names = {tool["name"] for tool in advertised["tools"]}
                assert names == project | ({"run_project_command"} if permission is True else set()), names
                assert all(not item.get("tools") for item in ordinary["input"])
                send([dict(call("exec_command"),namespace="")],stream,fail=True)
        facts["project_commands"] = True
        for denied in (dict(managed,namespace="other"), dict(call("shell"),namespace="functions"),
                       dict(call("write_stdin"),namespace=""),dict(call("shell_command"),namespace="functions"),
                       {"type":"local_shell_call","action":{"type":"exec","command":["export-marker"]}}):
            send([denied],stream,fail=True)
        send([managed,dict(forged,call_id="second")],stream,fail=True)
        # Child test agents may run a check but not create project files. Read
        # agents must be denied even when a caller supplies the ordinary flag.
        for role in ("test","read"):
            facts["agent_role"] = role
            sent = send([managed],stream,fail=role=="read")
            names = {tool["name"] for tool in sent["tools"][0]["tools"]}
            assert names == readers | ({"run_project_command"} if role == "test" else set()), names
            send([document],stream,fail=True)
        facts["agent_role"] = "component_lead"
    registry["projectSessions"]["project"] = [{"id":"component"}]
    facts["agent_role"] = "project_lead"
    send([managed])
    registry["projectSessions"]["project"].append({"id":"lead"})
    facts["agent_role"] = "component_lead"
    actor["pinnedContext"] = normal
    relay.policy.write_bytes(encode(registry))


def verify_governed(relay, backend, guard):
    ns = "mcp__gamesprout_project"
    reg = json.loads(relay.policy.read_bytes())
    reg["agents"]["component"]["pinnedContext"].update(isolated_work_order=True,isolated_executor=True)
    relay.policy.write_bytes(encode(reg))
    choices = ["change","inspect","verify","report"]
    check = {"type":"function","name":"ticket_checkpoint","parameters":{
        "type":"object","properties":{"next":{"type":"string","enum":choices},
                                      "reason":{"type":"string","minLength":1,"maxLength":500},
                                      "public_note":{"type":"string","maxLength":240}},
        "required":["next","reason"],"additionalProperties":False}}
    specs = [check, *({"type":"function","name":"ticket_"+tool} for tool in (
        "apply_patch","read_file","search_text","get_changes","build","find_files","list_directory","read_draft"))]
    specs.append({"type":"function","name":"collaboration_request"})
    control = {"stage":"act","decision":{"next":"change"}}
    ticket = {"number":1,"revision":2,"kind":"execute","phase":"running"}
    relay.ticket_context = lambda *unused: ({"ticket":ticket,"activity":{"lookup_control":control,"scope_counts":{}}},{})
    req = {"model":"local","input":[{"type":"compaction","encrypted_content":"restored"}],
           "tools":[{"type":"namespace","name":ns,"tools":specs}]}
    def call(name, marker, args=None):
        return {"type":"function_call","name":name,"namespace":ns,"call_id":marker,
                "status":"completed","arguments":json.dumps(args or {})}
    good = call("ticket_apply_patch","published-once")
    hidden = call("ticket_apply_patch","invalid-attempt-must-never-escape")
    wrong = {**good,"name":"run_isolated_command","namespace":"unrelated","call_id":"forbidden-marker"}
    checkpoint = call("ticket_checkpoint","decision",{"next":"inspect","reason":"Locate the declaration."})
    def reply(items, stream=True, usage=None):
        result = {"status":"completed","output":items}
        if usage is not None:
            result["usage"] = usage
        if not stream:
            return "application/json",encode(result)
        body = b": heartbeat\n\n"
        for item in items:
            for phase in ("added","done"):
                body += event({"type":"response.output_item."+phase,"item":item})
        return "text/event-stream",body+event({"type":"response.completed","response":result})+b"data: [DONE]\n\n"
    # Each planned sequence below specifies the first exposure to an independent
    # fault, including its original correction allowance. RecoveryRelayTests
    # covers the different behaviour when a later request shares that memory.
    first_exposure = itertools.count()
    def send(planned):
        relay.recovery_memory = guard.recovery_memory.Memory(
            relay.policy.with_name(f"scenario-{next(first_exposure)}.json"), guard.recovery_policy.PROTOCOL_HINTS)
        backend.planned, backend.attempts = list(planned), []
        c = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
        c.request("POST",relay.route+"/responses",encode({**req,"stream":planned[0][0]=="text/event-stream"}),
                  {"Content-Type":"application/json","thread-id":"child"})
        return c
    def exercise(planned, status, expected_attempts=None):
        if expected_attempts is None:
            expected_attempts = len(planned)
        c = send(planned)
        try:
            response = c.getresponse()
            data = response.read()
            assert response.status == status, (response.status, status, data.decode("utf-8", errors="replace"))
        finally:
            c.close()
        assert len(backend.attempts) == expected_attempts, (len(backend.attempts),expected_attempts,data[:512])
        assert len(backend.planned) == len(planned) - expected_attempts
        assert b"invalid-attempt-must-never-escape" not in data and b"forbidden-marker" not in data
        if expected_attempts==2:
            assert backend.attempts[0]["tools"] == backend.attempts[1]["tools"]
            assert backend.attempts[0]["input"] == backend.attempts[1]["input"]
            assert "before execution" in backend.attempts[1]["instructions"]
        if status==200:
            assert data==planned[expected_attempts-1][1]
        return data
    backend.response_code = 200
    facts = reg["agents"]["component"]["pinnedContext"]
    export_tools = [*specs,{"type":"function","name":"ticket_create_file"},
                    {"type":"function","name":"run_isolated_command"},
                    {"type":"function","name":"ticket_stage_text","parameters":{"type":"object","properties":{
                        "kind":{"type":"string","enum":["file","more","replacement"]}}}}]
    guarded = dict(output_only=True,native_commands=False,output_writable=False,
                   output_directory="D:/project/reports",output_filename="report.md")
    with patch.dict(facts,guarded), patch.dict(control,{},clear=True), patch.dict(
            req,tools=[{"type":"namespace","name":ns,"tools":export_tools}]):
        def menu():
            relay.policy.write_bytes(encode(reg))
            exercise([reply([call("ticket_read_file","read",{"path":"sample"})])],200)
            return {t["name"]:t for t in backend.received["tools"][0]["tools"]}
        disallowed = {"ticket_build","run_isolated_command","ticket_apply_patch","export_command","create_file"}
        for mode,prefix in (("private",None),("project",None),("private","reports")):
            facts["workspace_mode"] = mode
            facts["ticket_output_directory"] = prefix
            published = menu()
            assert (disallowed | {"ticket_create_file","ticket_stage_text"}).isdisjoint(published)
            assert "change" not in published["ticket_checkpoint"]["parameters"]["properties"]["next"]["enum"]
        facts.update(workspace_mode="project",ticket_output_directory="reports")
        published = menu()
        assert disallowed.isdisjoint(published) and "ticket_create_file" in published
        assert published["ticket_stage_text"]["parameters"]["properties"]["kind"]["enum"] == ["file"]
        assert published["collaboration_request"]["parameters"]["properties"]["action"]["enum"] == ["deliver"]
        stage = {"kind":"file","path":"reports/report.md","text":"summary"}
        for streaming in (False,True):
            exercise([reply([call("ticket_stage_text","staged",stage)],streaming)],200)
            exercise([reply([call("ticket_create_file","saved",dict(path=stage["path"],content="ok"))],streaming)],200)
            for invalid in (hidden,call("ticket_stage_text","forbidden-marker",dict(stage,kind="more")),
                            call("ticket_create_file","forbidden-marker",dict(path="reports/other.md",content="ok")),
                            call("ticket_create_file","forbidden-marker",dict(path="other/report.md",content="ok")),
                            call("collaboration_request","forbidden-marker",dict(action="create"))):
                exercise([reply([invalid],streaming)]*2,400)
    relay.policy.write_bytes(encode(reg))
    for stream in (True,False):
        exercise([reply([good],stream)],200)
        exercise([reply([hidden,wrong],stream),reply([good],stream)],200)
        err = exercise([reply([hidden,wrong],stream)]*2,400)
        assert "act" in json.loads(err)["error"]["message"]
    control.update(allow_replan=True,allow_inspection=True,preparatory_read=True)
    read = call("ticket_read_file","read-1",{"path":"src/rate.cpp"})
    exercise([reply([read])],200)
    exercise([reply([read,{**read,"call_id":"read-2"}]),reply([read])],200)
    assert not backend.attempts[0]["parallel_tool_calls"]
    assert "at most one tool call" in backend.attempts[1]["instructions"]
    exercise([reply([checkpoint])],200)
    exercise([reply([checkpoint,good]),reply([good])],200)
    control["allow_inspection"]=False
    exercise([reply([checkpoint]),reply([good])],400,expected_attempts=1)
    # Strata sends an announced function, argument fragments, an argument snapshot
    # and finally a completed item. Conflicting or orphaned fragments never escape.
    opened = {**good,"status":"in_progress","id":"fc-id","arguments":""}
    done = {**good,"id":"fc-id","arguments":'{"path":"rate.cpp"}'}
    def fragments(fragment, identity):
        return ("text/event-stream", b"".join(event(r) for r in [
            {"type":"response.output_item.added","item":opened},
            {"type":"response.function_call_arguments.delta","item_id":identity,"delta":fragment},
            {"type":"response.function_call_arguments.done","item_id":identity,"arguments":done["arguments"]},
            {"type":"response.output_item.done","item":done},
            {"type":"response.completed","response":{"status":"completed","output":[done]}}]))
    valid_fragments = fragments(done["arguments"],"fc-id")
    exercise([valid_fragments],200)
    exercise([fragments('{"path":"unexpected"}',"fc-id"),valid_fragments],200)
    exercise([fragments(done["arguments"],"wrong-id"),valid_fragments],200)
    incomplete = ("text/event-stream",event({"type":"response.output_item.done","item":good}))
    exercise([incomplete],502)
    exercise([("application/json",b" "*(guard.MAX_GOVERNED_RESPONSE+1))],502)
    transient = encode({"error":{"message":"Temporary upstream failure"}})
    for status in (429, 503):
        backend.response_code = status
        assert exercise([("application/json", transient)], status) == transient
    backend.response_code = 200
    # A valid partially received item followed by a client disconnect must not be sent or retried.
    backend.hold = (threading.Event(),threading.Event())
    c = send([reply([hidden,wrong])])
    try:
        assert backend.hold[0].wait(2)
        assert not select.select([c.sock],[],[],.1)[0]
    finally:
        c.close()
    assert backend.hold[1].wait(3) and len(backend.attempts)==1
    del backend.hold
    pair = [read,call("ticket_read_file","read-config",{"path":"src/host.cfg"})]
    search = call("ticket_search_text","references",{"query":"Rate"})
    def capped_reply(item, stream):
        result = {"status":"incomplete", "incomplete_details":{"reason":"max_output_tokens"}, "output":[item],
                  "usage":{"input_tokens":93452,"output_tokens":4096}}
        if stream:
            item_done = event({"type":"response.output_item.done", "output_index":0, "item":item})
            terminal = event({"type":"response.incomplete", "response":result})
            return "text/event-stream", item_done + terminal + b"data: [DONE]\n\n"
        return "application/json", encode(result)
    partial_text = {"type":"message","role":"assistant","status":"incomplete",
                    "content":[{"type":"output_text","text":"Inventory so far"}]}
    partial_read = {**read, "call_id":"invalid-attempt-must-never-escape", "status":"incomplete", "arguments":"{"}
    req["parallel_tool_calls"] = True
    control.clear()
    voluntary = call("ticket_checkpoint","voluntary-report",{"next":"report","reason":"The inventory is ready for review."})
    text = {"type":"message","role":"assistant","content":[{"type":"output_text","text":"Waiting for the next action."}]}
    for stream in (False,True):
        # The provider would make the same choice if retried. A registered voluntary decision needs one attempt.
        exercise([reply([voluntary],stream)] * 2, 200, expected_attempts=1)
        offered, = backend.attempts
        assert offered.get("tool_choice","auto") == "auto"
        assert check in offered["tools"][0]["tools"] and offered["parallel_tool_calls"] is False
        for args in ({"next":"report","reason":" "}, {"next":"deliver","reason":"Report ready."},
                     {"next":"report","reason":"Report ready.","action":"deliver"}):
            invalid = call("ticket_checkpoint","invalid-attempt-must-never-escape",args)
            exercise([reply([invalid],stream),reply([voluntary],stream)],400,expected_attempts=1)
        for invalid_json in ("{", "[]"):
            invalid = {**voluntary, "arguments":invalid_json}
            exercise([reply([invalid],stream),reply([voluntary],stream)],400,expected_attempts=1)
        exercise([reply([voluntary,read],stream)] * 2,400)

    announced = {**voluntary, "id":"fc-checkpoint", "status":"in_progress", "arguments":""}
    broken_arguments = ("text/event-stream", b"".join(event(record) for record in (
        {"type":"response.output_item.added","item":announced},
        {"type":"response.function_call_arguments.done","item_id":"fc-checkpoint","arguments":"{"},
        {"type":"response.completed","response":{"status":"completed","output":[voluntary]}})))
    exercise([broken_arguments,reply([voluntary])],400,expected_attempts=1)

    next_field = check["parameters"]["properties"]["next"]
    next_field["enum"] = ["report"]
    exercise([reply([checkpoint]),reply([voluntary])],400,expected_attempts=1)
    menu = backend.attempts[0]["tools"][0]["tools"]
    assert [tool for tool in menu if tool["name"] == "ticket_checkpoint"] == [check]
    exercise([reply([text])],200)
    next_field["enum"] = choices

    control.update(stage="execute",allow_inspection=False)
    exercise([reply([checkpoint]),reply([voluntary])],400,expected_attempts=1)
    menu = backend.attempts[0]["tools"][0]["tools"]
    optional, = [tool for tool in menu if tool["name"] == "ticket_checkpoint"]
    assert set(optional["parameters"]["properties"]["next"]["enum"]) == {"change","verify","report"}
    assert backend.attempts[0].get("tool_choice","auto") == "auto"
    exercise([reply([read])],200)
    control.clear()

    # An explicit client tool selection is narrower than the executor's registered capabilities.
    req["tool_choice"] = {"type":"allowed_tools", "mode":"auto", "tools":[
        {"type":"function", "namespace":ns, "name":"ticket_read_file"}]}
    exercise([reply([voluntary]),reply([read])],200)
    assert [tool["name"] for tool in backend.attempts[0]["tools"][0]["tools"]] == ["ticket_read_file"]
    req["tool_choice"] = "none"
    exercise([reply([voluntary]),reply([text])],200)
    assert backend.attempts[0]["tool_choice"] == "none"
    del req["tool_choice"]

    # A stale executor binding alone does not identify an active assignment.
    with patch.object(relay,"ticket_context",return_value=(None,{})), \
            patch.dict(req,input=[{"role":"user","content":"Inspect the fixture file."}]):
        exercise([reply([voluntary]),reply([read])],200)
        assert all(t["name"] != "ticket_checkpoint" for t in backend.attempts[0]["tools"][0]["tools"])

    for registered, stage in ((False,{}), (False,{"stage":"act","decision":{"next":"change"},"allow_replan":True}),
                              (True,{"stage":"act","decision":{"next":"change"},"allow_replan":False})):
        control.clear()
        control.update(stage)
        req["tools"][0]["tools"] = specs if registered else specs[1:]
        exercise([reply([voluntary]),reply([good])],200)
        first, retry = backend.attempts
        assert all(tool["name"] != "ticket_checkpoint" for tool in first["tools"][0]["tools"])
        assert "use ticket_checkpoint" not in first["instructions"].lower()
        assert "ticket_checkpoint" not in retry["instructions"].removeprefix(first["instructions"])
        exercise([reply([voluntary])] * 2,400)
    req["tools"][0]["tools"] = specs
    control.clear()
    for stream in (False,True):
        exercise([reply([read],stream)],200)
        published, = backend.attempts
        assert published["parallel_tool_calls"] is False
        assert "at most one tool call" in published["instructions"].lower(), published["instructions"]
        for partial in (partial_text, partial_read):
            err = exercise([capped_reply(partial,stream), reply([read],stream)],400,expected_attempts=1)
            assert json.loads(err)["error"]["code"] == "max_output_tokens"
        exercise([reply(pair,stream),reply([read],stream)],200)
        exercise([reply(pair,stream)] * 2,400)

    # DeepSeek ignores parallel_tool_calls. A batch of safe reads must reach the native
    # runner even when the client executes them serially. A write never rides with a read.
    with patch.object(relay.counter, "deepseek", True):
        # SSE framing for a long generation can exceed the short-response buffer.
        mime, wire = reply([read], True)
        with patch.dict(req, max_output_tokens=16384):
            exercise([(mime, b":" + b" " * guard.MAX_GOVERNED_RESPONSE + b"\n\n" + wire)], 200)
        for stream in (False, True):
            for partial in (partial_text, partial_read):
                with patch.dict(req, max_output_tokens=4096):
                    failure = exercise([capped_reply(partial,stream), reply([read],stream)],400,expected_attempts=1)
                error = json.loads(failure)["error"]
                assert error["code"] == "max_output_tokens" and "4096" in error["message"], error
                assert "输入 93452、输出 4096" in error["message"], error
                assert "Inventory so far" not in error["message"]
            exercise([reply(pair,stream)],200)
            exercise([reply([read,good],stream)] * 2,400)
            journal = relay.policy.parent / "provider-usage.jsonl"
            before = len(journal.read_bytes().splitlines()) if journal.exists() else 0
            usage = {"input_tokens":600,"output_tokens":27,"input_tokens_details":{"cached_tokens":256}}
            exercise([reply([read,good],stream,usage),reply([read],stream,usage)],200)
            rows = list(map(json.loads,journal.read_bytes().splitlines()[before:]))
            assert len(rows) == 2 and rows[0]["request_id"] == rows[1]["request_id"]
            assert [row["retry"] for row in rows] == [False, True]
            with patch.object(relay, "limits", (0, 0, 0), create=True):
                rejected = exercise([reply([read,good],stream,usage), reply([read],stream,usage)],400,expected_attempts=1)
                assert "自动重试次数已达上限" in json.loads(rejected)["error"]["message"]
            assert all((r["input"],r["cached"],r["output"]) == (600,256,27) for r in rows)
    for provider in ("deepseek", "basalt"):
        with patch.multiple(relay.counter, deepseek=provider == "deepseek", provider=provider, create=True):
            # Host activity changes every round. The history before the latest receipt
            # must stay reusable without inserting a new user turn into a tool sequence.
            history = [read, {"type":"function_call_output","call_id":read["call_id"],"output":"first evidence"},
                       search, {"type":"function_call_output","call_id":search["call_id"],"output":"second evidence"}]
            samples = []
            for count in (1,2):
                state = {"ticket":ticket,"activity":{"scope_counts":{},"completed_lookups":count}}
                with patch.object(relay,"ticket_context",return_value=(state,{})), patch.dict(req,input=history[:2*count]):
                    exercise([reply([search])],200)
                    sent = backend.attempts[0]["input"]
                    assert sent[-1]["type"] == "function_call_output" and sent[-1]["call_id"] == history[2*count-1]["call_id"]
                    assert "completed_lookups" not in str(sent[:-1]) and "completed_lookups" in str(sent[-1])
                    assert sent[-1]["output"][0]["text"] == history[2*count-1]["output"]
                    samples.append(sent)
            assert samples[0][:-1] == samples[1][:len(samples[0])-1]
            raw = {"ok":True, "path":"src/rate.cpp", "version":"same-hash", "next_line":51,
                   "lines":[{"number":i,"text":"\tstd::string data;  ", "truncated":i == 42} for i in range(31,51)]}
            receipt = {"type":"function_call_output","call_id":read["call_id"],
                       "output":[{"type":"input_text","text":json.dumps(raw)}]}
            with patch.dict(req,input=[read, receipt]):
                exercise([reply([search])],200)
                sent = backend.attempts[0]["input"]
                packed = sent[-1]["output"][0]["text"]
                rows = json.loads(packed)
                assert len(packed) < len(encode(raw)) * .75
                assert rows["lines"] == [[i["number"],i["text"]] for i in raw["lines"]]
                assert rows["truncated_lines"] == [42] and rows["version"] == "same-hash" and rows["next_line"] == 51
                assert json.loads(guard.compact_lookup(packed,"ticket_read_file",240))["observed_range"] == [31,50]

    il = {"ok":True,"view":"il","path":"src/demo.dll","offset":64,"method":"0x06000003","truncated":False,
          "items":[f"IL_{i:04x}: ldc.i4.1" for i in range(64,84)]}
    compact = json.loads(guard.compact_lookup(json.dumps(il),"rea_inspect",270))
    assert compact["method"] == il["method"] and compact["offset"] == 64
    assert compact["truncated"] and 0 < len(compact["items"]) < len(il["items"])
    assert compact["next_offset"] == 64 + len(compact["items"])
    diff = dict(il,view="compare",other="src/new.dll",cache_hit=False)
    del diff["method"]
    compact = json.loads(guard.compact_lookup(json.dumps(diff),"rea_inspect",320))
    assert compact["other"] == diff["other"] and compact["cache_hit"] is False
    assert compact["truncated"] and 0 < len(compact["items"]) < len(diff["items"])
    assert compact["next_offset"] == 64 + len(compact["items"])

    control.update(stage="act",decision={"next":"inspect"},allow_inspection=True,allow_replan=True)
    pages = [call("ticket_read_file", f"page-{i}", {"path":"src/ledger", "start_line":i, "line_count":1})
             for i in range(1,4)]
    batch = [*pair, search, call("ticket_find_files","find",{"pattern":"*.cfg"}),
             call("ticket_list_directory","list",{"path":"src"}), *pages]
    invalid_lead = {**read,"call_id":"invalid-attempt-must-never-escape"}
    build = call("ticket_build","build-in-batch",{"system":"cmake","cwd":"src"})
    for stream in (False,True):
        exercise([reply(pair,stream)] * 2,200,expected_attempts=1)
        exercise([reply(batch,stream)],200)
        published, = backend.attempts
        assert published["parallel_tool_calls"] is True
        assert "8" in published["instructions"] and "read" in published["instructions"].lower(), published["instructions"]
        # Checkpoint remains a separate choice when replanning is allowed.
        exercise([reply([checkpoint],stream)],200)
        for invalid in ([invalid_lead,checkpoint], [checkpoint,{**checkpoint,"call_id":"second-choice"}],
                        [invalid_lead,hidden], [invalid_lead,build], [invalid_lead,wrong],
                        [invalid_lead,invalid_lead], [invalid_lead,*batch],
                        [call("ticket_read_file",f"requested-{n}",{"path":"src/rate.cpp","line_count":n}) for n in (400,500)],
                        [read,call("ticket_read_file","explicit-defaults",{"path":"src/rate.cpp","start_line":1,"line_count":80})]):
            result = exercise([reply(invalid,stream)] * 2,400)
            assert "error" in json.loads(result) and b'"type":"function_call"' not in result, result
        exercise([reply([invalid_lead,hidden],stream),reply(batch,stream)],200)
        with patch.dict(req,parallel_tool_calls=False):
            exercise([reply(pair,stream),reply([read],stream)],200)
            assert backend.attempts[0]["parallel_tool_calls"] is False
        exercise([capped_reply(partial_read,stream)],400)
    # Pause after a complete first read. Its bytes must stay buffered while a later item can invalidate the batch.
    invalid_sse = reply([invalid_lead,build])
    first_done = event({"type":"response.output_item.done","item":invalid_lead})
    split = invalid_sse[1].index(first_done) + len(first_done)
    prefix_sent, send_tail = threading.Event(), threading.Event()
    backend.pause_after = split,prefix_sent,send_tail
    client = send([invalid_sse,invalid_sse])
    try:
        assert prefix_sent.wait(2)
        assert not select.select([client.sock],[],[],.1)[0], "The relay released bytes from the first read"
        send_tail.set()
        response = client.getresponse()
        result = response.read()
        assert response.status == 400 and "error" in json.loads(result) and b"invalid-attempt-must-never-escape" not in result
        assert len(backend.attempts) == 2
    finally:
        send_tail.set()
        client.close()
        del backend.pause_after
    # Both items can look complete individually while the response as a whole is truncated.
    cut = b"".join(event({"type":"response.output_item.done","item":item}) for item in (invalid_lead,search))
    exercise([("text/event-stream",cut)],502)
    control.clear()
    ticket.update(title="Inventory component ownership",acceptance="Report verified entries and unresolved owners.")
    control.update(stage="checkpoint",recent=1,covered=1,allow_inspection=False)
    # A completed item is still provisional until the whole response reaches its terminal event.
    blank = call("ticket_checkpoint","invalid-attempt-must-never-escape",{"next":"report","reason":" "})
    complete = reply([blank])
    cut = ("text/event-stream",event({"type":"response.output_item.done","output_index":0,"item":blank}))
    for responses, status, rejected in (([complete,cut],400,[1]), ([cut],502,[]), ([complete,complete],400,[1])):
        with patch.object(guard,"event",wraps=guard.event) as events:
            data = exercise(responses,status,expected_attempts=1)
        checks = [entry.kwargs for entry in events.call_args_list if entry.kwargs.get("kind") == "tool_validation"]
        assert [check["attempt"] for check in checks] == rejected, checks
        assert all(check["released"] is False and "reason" in check["decision"] for check in checks), checks
        assert json.loads(data)["error"]["message"] and b"response.output_item" not in data
    valid = call("ticket_checkpoint","chosen",{"next":"change","reason":"Evidence includes the complete source."})
    exercise([reply([valid])],200)
    exercise([reply([valid,valid]),reply([valid])],400,expected_attempts=1)
    report = call("ticket_checkpoint", "inventory-limit", {
        "next":"report", "reason":"Two entries verified; remaining owners are unknown.",
        "public_note":"Reporting the extent of the inventory."})
    for stream in (False,True):
        error = json.loads(exercise([reply([checkpoint],stream),reply([report],stream)],400,expected_attempts=1))["error"]["message"]
        first, = backend.attempts
        menu, = first["tools"][0]["tools"]
        props = menu["parameters"]["properties"]
        assert set(props["next"]["enum"]) == {"change","verify","report"}
        assert props["reason"] == check["parameters"]["properties"]["reason"]
        assert "If a particular fact is missing, choose inspect" not in first["instructions"], first["instructions"]
        assert all(option in error for option in ["next", "inspect", *props["next"]["enum"]]), error
        for selection, expected in (({}, "缺失"), ({"next":None}, "null"), ({"next":[]}, "list"),
                                    ({"next":"sk-private-fixture"}, "长度")):
            bad_next = call("ticket_checkpoint","invalid-attempt-must-never-escape",{**selection, "reason":"Review."})
            data = exercise([reply([bad_next],stream),reply([report],stream)],400,expected_attempts=1)
            assert expected in json.loads(data)["error"]["message"] and b"sk-private-fixture" not in data
        for reason in (" ", "x" * 501, "\U0001f4c1" * 251):
            bad_reason = call("ticket_checkpoint","invalid-attempt-must-never-escape",{"next":"report","reason":reason})
            result = exercise([reply([bad_reason],stream),reply([report],stream)],400,expected_attempts=1)
            error = json.loads(result)["error"]["message"]
            assert "reason" in error and "500" in error, error
        at_limit = call("ticket_checkpoint","limit",{"next":"report","reason":"x"*500})
        exercise([reply([at_limit],stream)],200)

    # Intersect the current gate with the tools supplied by this caller.
    # A one-choice menu still requires an explicit selection.
    check["parameters"]["properties"]["next"]["enum"] = ["inspect","report"]
    for stream in (False,True):
        for items in ([valid],[]):
            exercise([reply(items,stream)] * 2,400,expected_attempts=1)
            menu, = backend.attempts[0]["tools"][0]["tools"]
            assert menu["parameters"]["properties"]["next"]["enum"] == ["report"]
        exercise([reply([report],stream)],200)


if __name__ == "__main__":
    main()
