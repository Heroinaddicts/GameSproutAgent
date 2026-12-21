"""Verify which upstream Responses items actually reach a project coordinator's HTTP client."""
import http.client
import importlib.util
import json
import select
import sys
import tempfile
import threading
from collections import Counter
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
from urllib.parse import urlsplit

from BudgetRelayTests import workflow_summary, agent_facts, encode, ticket_call_policy


class CheckedServer(ThreadingHTTPServer):
    # Join request handlers before inspecting their failures. HTTPServer's
    # default error handler merely prints a traceback and lets CTest pass.
    daemon_threads = False

    def __init__(self, *args):
        self.failures = []
        super().__init__(*args)

    def handle_error(self, request, client_address):
        self.failures.append(sys.exception())


class Upstream(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def expect_close(self, observed):
        ready,_,_ = select.select([self.connection],[],[],4)
        assert ready, "Relay did not close this rejected request"
        try:
            assert self.connection.recv(1) == b"", "Unexpected bytes after request"
        except ConnectionResetError:
            pass
        observed.set()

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
        if body is getattr(self.server, "oversized", None):
            # The relay must reject by Content-Length before reading a body.
            self.expect_close(self.server.rejected_size)
            return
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
            self.expect_close(hold[1])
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
        server.server_close()
        if server.failures:
            raise ExceptionGroup("Unexpected HTTP fixture exception", server.failures)


def event(record, multiline=False):
    data = json.dumps(record, indent=2 if multiline else None).encode()
    return b"".join(b"data: " + line + b"\r\n" for line in data.splitlines()) + b"\r\n"


def verify(relay, backend):
    ns = "unregistered"
    dispatch = "collaboration_request"
    inbox = "collaboration_inbox"
    tools = [{"type": "function", "name": dispatch},
             {"type": "function", "name": inbox}]
    text = {"type": "message", "role": "assistant", "content": [{"type": "output_text", "text": "Waiting for delivery."}]}
    calls = [{"type": "function_call", "name": dispatch, "arguments": "{}", "call_id": "registered"},
             {"type": "function_call", "name": inbox, "arguments": "{}", "call_id": "registered-flat"}]

    def post(output, stream, allowed, only_completed=False, in_progress=None, damage=None):
        result = {"status": "completed", "output": output}
        if damage:
            result["usage"] = {"input_tokens":311,"output_tokens":17}
        if stream:
            body = b": heartbeat\r\n\r\n"
            if in_progress is not None:
                body += event({"type": "response.in_progress",
                               "response": {"status": "in_progress", "output": in_progress}})
            if not only_completed:
                for index,item in enumerate(output):
                    body += event({"type":"response.output_item.added","item":item,"output_index":index},multiline=True)
                    done = event({"type":"response.output_item.done","item":item,"output_index":index},multiline=True)
                    if damage not in ("missing","late"):
                        body += done
                    if damage=="duplicate":
                        body += done
            body += event({"type": "response.completed", "response": result}, multiline=True)
            if damage=="late":
                body += done
            body += b"data: [DONE]\r\n\r\n"
        else:
            body = encode(result)
        backend.reply = ("text/event-stream" if stream else "application/json", body)
        client = http.client.HTTPConnection("127.0.0.1", relay.server_port, timeout=5)
        try:
            client.request("POST", "/private/v1/responses", encode({"model": "local", "input": "Deliver the task",
                           "tools": [*tools,{"type":"function","name":"run_project_command"},
                                     {"type":"function","name":"read_file"}],
                           "stream": stream}), {"Content-Type": "application/json", "thread-id": "thread"})
            response = client.getresponse()
            received = response.read()
        finally:
            client.close()
        assert backend.received["tools"] == tools, backend.received
        if allowed:
            assert response.status == 200 and received == body, (output, received)
        else:
            assert response.status == 400 and json.loads(received)["error"]["message"], (output,response.status,received.decode())
            assert b"forbidden-marker" not in received and b"response.completed" not in received
            assert b"response.output_item" not in received and b"response.in_progress" not in received

    journal = relay.policy.parent/"provider-usage.jsonl"
    with patch.object(relay,"limits",(0,0,1),create=True):
        for args in (dict(action="create",peer="component",title="Read fixture",acceptance="Report"),
                     dict(action="sign",number=1,revision=3)):
            item = dict(calls[0],id="fc-"+args["action"],call_id="call-"+args["action"],
                        status="completed",arguments=json.dumps(args))
            for damage in ("ok","missing","duplicate","late"):
                before = len(journal.read_bytes().splitlines()) if journal.exists() else 0
                post([item],True,damage=="ok",damage=damage)
                row, = map(json.loads,journal.read_bytes().splitlines()[before:])
                assert (row["input"],row["output"],row["retry"])==(311,17,False),row

    forbidden = [
        {"type": "function_call", "namespace": "functions", "name": "exec_command"},
        {"type": "function_call", "name": "run_project_command", "arguments": "{}"},
        {"type": "local_shell_call", "action": {"type": "exec", "command": ["noop"]}},
        {"type": "custom_tool_call", "name": "apply_patch", "input": ""},
        {"type": "function_call_output", "name": "gamesprout_collaboration_event", "output": "{}"},
        {"type": "function_call", "name": "unregistered_function"},
        {"type":"function_call","name":ns+"::ticket_read_file","call_id":"stale","arguments":'{"path":"x"}'},
        {"type":"function_call","name":dispatch,"namespace":"functions"},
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
    with tempfile.TemporaryDirectory() as scratch:
        repeated = []
        project = Path(scratch).resolve()/"project"
        project.mkdir()
        ticket = project.parent/"workspaces"/digest(b"demo")/"tickets"/"1"
        ticket.mkdir(parents=True)
        (ticket/"identity.json").write_bytes(encode(dict(projectRoot=str(project),projectId="demo",number=1,
            actorId="reader",version=1,workspaceId="ws",writableDirectories=["src"])))
        for i in range(4):
            identity = ["thread","turn",str(i)]
            path = Path(scratch, digest("\0".join(identity).encode()) + ".json")
            args = {"path":"src/Calculator.dll","view":"types"}
            result = dict(args, ok=True, items=["Calculator"], cache_hit=i>0)
            path.write_bytes(encode(dict(thread="thread", turn="turn", id=str(i), status="completed",
                name="rea_inspect", args=args, output=json.dumps(result),ticketDirectory=str(ticket),
                cwd=str(project),session="reader",ticketNumber=1,ticketRevision=2,workspaceId="ws",startedMs=i+1)))
            row = receipt_header(path,i)
            assert row and row["workspaceId"]=="ws" and row["ticketNumber"]==1
            repeated.append(row)
        assert len({r["observation"] for r in repeated}) == 1
        assert lookup_control(repeated, (), "turn")["stage"] == "checkpoint"
    with tempfile.TemporaryDirectory() as temporary, CheckedServer(("127.0.0.1", 0), Upstream) as backend, \
            CheckedServer(("127.0.0.1", 0), guard.Handler) as relay:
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
        relay.counter = SimpleNamespace(local=False, deepseek=False, count=lambda body, auth, **kwargs: len(encode(body)))
        # The in-process relay has no desktop reader draining its event pipe.
        # Avoid blocking a request thread on CTest's stdout while keeping
        # the targeted event assertions in verify_governed.
        with patch.object(guard,"event",lambda **fields: None), running(backend), running(relay):
            verify(relay, backend)
            verify_isolation(relay, backend, guard)
            verify_exports(relay, backend)
            verify_governed(relay, backend, guard)
        print("PASS: coordinator, isolated work, protected export and ordinary project JSON/SSE menus")


def verify_isolation(relay, backend, guard):
    schema = lambda name: {"type": "function", "name": name}
    ns = ""
    workspace = ["run_isolated_command", "ticket_list_directory", "ticket_find_files", "ticket_search_text",
                 "ticket_read_file", "ticket_create_file", "ticket_apply_patch", "ticket_get_changes", "ticket_build"]
    process = {"ticket_build":{"system":"cmake","cwd":"."},"run_isolated_command":{"command":"pwd"}}
    declared = ticket_declarations(guard)
    workspace_definitions = [declared[name] if name in process else schema(name) for name in workspace]
    definitions = [*workspace_definitions,schema("delegate_tasks"),schema("collaboration_inbox"),
                   schema("run_project_command"),
                   {"type":"function","name":"exec_command"}, {"type":"custom","name":"apply_patch"}]
    registry = json.loads(relay.policy.read_bytes())
    component = {**agent_facts("component","project"),"session_id":"component","agent_role":"component_lead",
                 "project_commands":True,"relative_directories":["."]}
    registry["agents"]["component"] = {"target":0,"project":"project","thread":"child"}
    for isolated, executor in ((True, True), (True, False), (False, False)):
        registry["agents"]["component"]["pinnedContext"] = {**component,"isolated_work_order":isolated,"isolated_executor":executor}
        if executor:
            registry["agents"]["component"]["pinnedContext"]["ticket_call_policy"] = ticket_call_policy()
        relay.policy.write_bytes(encode(registry))
        if isolated:
            state = {"ticket":dict(number=1,revision=2,kind="execute" if executor else "review",phase="running"),
                     "workflow":workflow_summary(2,executing=executor)}
            relay.ticket_context = lambda *unused: (state,{})
        probes = [(ns, name, executor, 200) for name in workspace] if isolated else [("","exec_command",False,200)]
        probes.append((ns,"run_project_command",not isolated,200))
        if isolated:
            probes += [("","exec_command",False,200), (ns,"delegate_tasks",False,201),
                       (ns,"ticket_create_file",executor,201), (ns,"ticket_apply_patch",executor,201)]
        for namespace, tool, allowed, status in probes:
            backend.response_code = status
            output = {"type":"function_call","name":tool,"namespace":namespace,"call_id":"id","arguments":"{}"}
            if tool in process:
                output["arguments"] = json.dumps(process[tool])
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
                assert advertised == [*expected,schema("collaboration_inbox")], advertised
            else:
                assert "exec_command" not in str(advertised) and all(name not in str(advertised) for name in workspace)
                assert "run_project_command" in str(advertised)
            assert (response.status == status and result == body) if allowed else response.status >= 400, result


def verify_exports(relay, backend):
    ns = "unregistered"
    # Check the schema received by the upstream, including rewrites of
    # deferred declarations. The per-file limit also applies to a full tree.
    limits = ("All modes limit each input file to 512 MiB. Omit for an automatic filtered view up to "
              "512 MiB total / 20000 entries. [\".\"] requests the full filtered view without the automatic aggregate limits.")
    export_inputs = {"type":"array","maxItems":64,"uniqueItems":True,
                     "items":{"type":"string","minLength":1},
                     "description":"List the exact project-relative files needed, or [] for an empty workspace. "+limits}
    def check_export_projection(sent):
        tool, = (t for t in sent["tools"] if t.get("name")=="export_command")
        inputs = tool["parameters"]["properties"]["inputs"]
        assert inputs == export_inputs, inputs
        assert limits in sent["instructions"], sent["instructions"]

    registry = json.loads(relay.policy.read_bytes())
    actor = registry["agents"]["component"]
    normal = actor["pinnedContext"]
    readers = {"read_file","search_text","list_directory","rea_inspect"}
    publishers = {"create_file","export_command"}
    forbidden = ("edit_file","exec_command","local_shell","shell","shell_command","write_stdin",
                 "apply_patch","delegate_tasks","spawn_agent","collaboration_request","run_isolated_command","run_project_command")
    from BudgetRelayTests import view_inputs
    from TicketWorkStateTests import inspection_tool
    def fn(name):
        return inspection_tool() if name == "rea_inspect" else {"type":"function","name":name}
    group = [fn(n) for n in sorted(readers | publishers | set(forbidden))]
    tools = [*group,fn("exec_command"),{"type":"local_shell"},{"type":"custom","name":"apply_patch"},
             {"type":"namespace","name":"other","tools":[fn("export_command")]}]
    def call(name, **args):
        return {"type":"function_call","name":name,"call_id":"export-marker",
                "status":"completed","arguments":json.dumps(args)}
    def read_events(item):
        return [{"type":"response.output_item.added","item":dict(item,status="in_progress",arguments="")},
                {"type":"response.function_call_arguments.delta","item_id":item["id"],"delta":item["arguments"]},
                {"type":"response.function_call_arguments.done","item_id":item["id"],"arguments":item["arguments"]}]
    def send(items, stream=False, *, prefix=b"", fail=False, definitions=tools, preflight=False, **extra):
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
        assert len(backend.attempts)==(0 if preflight else 1), (r.status,received[:320])
        if fail:
            assert r.status == 400 and b"export-marker" not in received and b"output_item" not in received, received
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
    corrected = dict(original,name="read_file")
    with patch.dict(registry["projectSessions"],project=[member]), patch.dict(actor,pinnedContext=owner):
        for output_only in (False,True):
            owner.update(output_only=output_only,sandbox="read-only" if output_only else "workspace-write")
            write_path = "@output/清单.txt" if output_only else "src/demo.txt"
            for stream in (False,True):
                for stale in (flat,original):
                    prefix = b"".join(map(event,read_events(stale)))
                    send([stale],stream,prefix=prefix,fail=True)
                sent = send([corrected],stream,prefix=b"".join(map(event,read_events(corrected))))
                assert [t["name"] for t in sent["tools"] if t["name"].endswith("read_file")] == ["read_file"]
                for name, args in (("list_directory",{"path":".","offset":0}),
                                   ("search_text",{"query":ns+"::ticket_read_file","limit":5})):
                    stale = dict(call("ticket_"+name,**args),id="fc-query")
                    send([stale],stream,prefix=b"".join(map(event,read_events(stale))),
                         fail=True)
                    send([dict(stale,name=name)],stream)
                for denied in (dict(original,namespace="other"),call("ticket_read_file",path="demo",root="."),
                               call("ticket_read_file",path="../elsewhere"),call("ticket_read_file",path="@output/report"),
                               call("ticket_create_file",path=write_path,content="x")):
                    send([denied],stream,fail=True)
                send([original],stream,fail=True,definitions=[*group,fn("read_file")],preflight=True)
                send([original],stream,fail=True,tool_choice="none")
                send([original],stream,fail=True,tool_choice=fn("list_directory"))
                with patch.dict(owner, workspace_roots=["/project","/extra"], workspace_labels=[".","/extra"]):
                    send([original],stream,fail=True)
                    reader = dict(fn("read_file"), parameters={"type":"object","required":["path"],
                        "properties":{"root":{"type":"string"},"path":{"type":"string"}},"additionalProperties":False})
                    explicit = call("read_file", root="/extra", path="src/demo.txt")
                    forwarded = send([explicit], stream, definitions=[reader])
                    schema = forwarded["tools"][0]["parameters"]["properties"]["root"]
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
            assert {t["name"] for t in sent["tools"]} == readers | publishers, [t.get("name",t.get("type")) for t in sent["tools"]]
            schemas = {t["name"]:t["parameters"] for t in sent["tools"] if t["name"] in publishers}
            command = schemas["export_command"]
            assert set(command["required"]) == {"path","command"} and "root" not in schemas["create_file"]["properties"]
            assert set(command["properties"]) == {"path","command","inputs"}
            check_export_projection(sent)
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
    for role in ("project_lead","component_lead"):
        member = {"id":facts["session_id"],"role":"project_main" if role=="project_lead" else "component"}
        with patch.dict(registry["projectSessions"],project=[member]), patch.dict(
                facts,agent_role=role,output_create_only=True):
            for protected in (True,False):
                facts.update(output_only=protected,sandbox="read-only" if protected else "workspace-write")
                for stream in (False,True):
                    sent = send([document],stream)
                    names = {t["name"] for t in sent["tools"]}
                    assert "create_file" in names and "export_command" not in names
                    assert "output_create_only" not in str(sent)
                    send([cli],stream,fail=True)
                for invalid in (call("read_file",path="@output/private.txt"),
                                call("create_file",path="@OUTPUT/other.txt",content="ignored")):
                    send([invalid],fail=True)
                with patch.dict(facts,output_writable=False):
                    send([document],fail=True)
    send([call("export_command",path="摘要.txt",command="printf sample")])
    send([call("export_command",path="nested/摘要.txt",command="ignored")],fail=True)
    send([call("create_file",path="@output/nested/摘要.txt",content="ignored")],fail=True)
    send([call("create_file",path="@output/../outside",content="x")],fail=True)
    facts["output_writable"] = False
    for item in (cli,document):
        sent = send([item],True,fail=True)
        assert {t["name"] for t in sent["tools"]} == readers
        assert "@output/" not in sent["instructions"] and "create_file" not in sent["instructions"]
    facts.update(output_only=False,output_writable=True,native_commands=False,project_commands=False,sandbox="workspace-write")
    project = readers | publishers | {"edit_file","delegate_tasks","collaboration_request"}
    # Exercise the same view enumeration checked against the live registration
    # by ReaInspection.exercise, through the actual HTTP menu and response path.
    registration = inspection_tool()
    views = registration["parameters"]["properties"]["view"]["enum"]
    shapes = view_inputs()
    assert shapes.keys() <= set(views)
    for view in views:
        args = {"view":view}
        paths, method = shapes.get(view,(1,False))
        if paths:
            args["path"] = "src/old.bin"
        if paths == 2:
            args["other"] = "src/new.bin"
        if method:
            args.update(method="0x06000001",expected_sha256="a"*64)
        sent = send([call(registration["name"],**args)])
        assert registration in sent["tools"]
    for stream in (False,True):
        for denied in (dict(call("exec_command"),namespace=""),call("shell_command"),call("write_stdin"),
                       {"type":"local_shell_call","action":{"type":"exec","command":["export-marker"]}},
                       {"type":"custom_tool_call","name":"apply_patch","input":"export-marker"}):
            sent = send([denied],stream,fail=True)
            assert {t["name"] for t in sent["tools"]} == project and len(sent["tools"]) == len(project)
            assert "export_command" in sent["instructions"] and all(not i.get("tools") for i in sent["input"])
            check_export_projection(sent)
        for valid in (call("create_file",path="src/demo",content="example"),call("edit_file",path="src/demo"),
                      call("collaboration_request",action="create"),call("delegate_tasks"),cli,
                      call("rea_inspect",path="sample.txt",limit=100),call("rea_inspect",path="sample.txt",limit=False),
                      call("rea_inspect",view="catalog"),call("rea_inspect",view="inventory",query="managed"),
                      call("rea_inspect",path="a.dll",view="compare",other="b.dll"),
                      call("rea_inspect",path="a.dll",view="inspect_managed_artifact"),
                      call("rea_inspect",path="a.dll",view="compare_managed_members",other="b.dll"),
                      call("rea_inspect",path="demo.dll",view="il",query="Calculator"),
                      call("rea_inspect",path="demo.dll",view="il",method="0x06000002",expected_sha256="a"*64,offset=4,limit=20)):
            send([valid],stream)
        for invalid in (dict(method="0x06000002"),dict(expected_sha256="a"*64),
                        *(dict(method="0x06000002",expected_sha256=sha) for sha in ("A"*64,"a"*63,"a"*65,None))):
            send([call("rea_inspect",path="demo.dll",view="il",**invalid)],stream,fail=True)
        send([call("rea_inspect",path="demo.dll",view="il",command="ignored")],stream,fail=True)
        send([call("rea_inspect",path="../outside",limit=100)],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare",other="../outside")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare",other="D:/other.dll")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="compare_artifacts",other="../outside")],stream,fail=True)
        # Missing a comparison input is a tool error. Preserve the call so the
        # host can report it, even alongside another independent read.
        comparison = call("rea_inspect",path="a.dll",view="compare_managed_members")
        send([comparison],stream)
        send([comparison,dict(call("read_file",path="b"),call_id="second")],stream)
        send([call("rea_inspect",path="a.dll",view="inspect_wasm_artifact")],stream,fail=True)
        send([call("rea_inspect",path="a.dll",view="catalog")],stream)
        send([call("rea_inspect",path="../escape",view="catalog")],stream,fail=True)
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
                names = {tool["name"] for tool in ordinary["tools"]}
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
            names = {tool["name"] for tool in sent["tools"]}
            assert names == readers | ({"run_project_command"} if role == "test" else set()), names
            send([document],stream,fail=True)
        facts["agent_role"] = "component_lead"
    registry["projectSessions"]["project"] = [{"id":"component"}]
    facts["agent_role"] = "project_lead"
    send([managed])
    registry["projectSessions"]["project"].append({"id":"lead"})
    # A coordinator's own protected document does not grant a project reader,
    # editor or command channel. Publishing remains separate from dispatch.
    coordinator = [*tools,fn("collaboration_inbox")]
    dispatch = dict(call("collaboration_request",action="create",peer="lead",title="Check",
                         acceptance="Return findings"),call_id="dispatch")
    inbox = dict(call("collaboration_inbox",number=2),call_id="inspect")
    collaboration = {"collaboration_inbox","collaboration_request"}
    def lead(items, stream=False, **opts):
        return send(items,stream,definitions=coordinator,**opts)
    with patch.dict(facts,output_only=True,output_create_only=True,output_writable=True,
                    output_directory="E:/configured",output_filename="清单.txt",sandbox="read-only"):
        for stream in (False,True):
            for items in ([document],[dispatch],[inbox],[dispatch,inbox]):
                published = lead(items,stream,input=[{"role":"user","content":"Prepare a document."}])
                assert {t["name"] for t in published["tools"]} == collaboration | {"create_file"}
                assert published["tool_choice"] == "required"
                schema = next(t["parameters"] for t in published["tools"] if t["name"]=="create_file")
                assert "root" not in schema["properties"] and "pattern" in schema["properties"]["path"]
                assert "@output/" in published["instructions"] and "patches or delegation" not in published["instructions"]
            for bad in (cli,managed,call("read_file",path="demo"),call("edit_file",path="demo"),
                        call("create_file",path="demo.txt",content="x"),
                        call("create_file",path="@output/other.txt",content="x"),
                        call("create_file",path="@output/清单.txt",content="x",root=".")):
                lead([bad],stream,fail=True)
            lead([dispatch,document],stream,fail=True)
            with patch.dict(facts,output_parts=True,output_parts_required=True):
                part = call("create_file",path="@output/清单.txt",part=1,final=False,content="section")
                lead([part],stream)
                lead([document],stream,fail=True)
                lead([call("create_file",path="@output/清单.txt",part=0,final=False,content="x")],stream,fail=True)
            for key in ("output_only","output_create_only","output_writable"):
                with patch.dict(facts,{key:False}):
                    menu = lead([dispatch],stream)["tools"]
                    assert {t["name"] for t in menu} == collaboration
                    lead([document],stream,fail=True)
            with patch.dict(facts,verificationOnly=True):
                lead([document],stream,fail=True)
            for turn in (dict(request_kind="compaction"),dict(request_kind="turn",thread_source="subagent")):
                lead([document],stream,fail=True,client_metadata={"x-codex-turn-metadata":json.dumps(turn)})
    facts["agent_role"] = "component_lead"
    actor["pinnedContext"] = normal
    relay.policy.write_bytes(encode(registry))


def ticket_declarations(guard):
    """Native declarations before workflow and current-round menu restrictions."""
    from TicketWorkStateTests import inspection_tool

    def ticket_tool(name, required, **fields):
        fields["public_note"] = dict(type="string",maxLength=guard.DOC["NoteUnits"])
        return dict(type="function",name=name,parameters=dict(type="object",properties=fields,
                    required=required,additionalProperties=False))
    string = dict(type="string")
    positive = dict(type="integer",minimum=1)
    definitions = [
        ticket_tool("ticket_read_file",["path"],path=string,start_line=dict(positive,maximum=8*1024*1024),
                    line_count={**positive,"x-host-page":"quantity"}),
        ticket_tool("ticket_find_files",["pattern"],path=string,pattern=string,
                    limit=dict(positive,default=100,maximum=200)),
        ticket_tool("ticket_search_text",["query"],path=string,query=string,limit=positive),
        ticket_tool("ticket_list_directory",[],path=string,offset=dict(type="integer",minimum=0,maximum=2**31-201),
                    limit=positive),
        ticket_tool("ticket_checkpoint",["next","reason"],next=dict(string,enum=["inspect","change","verify","report"]),
                    reason=dict(string,minLength=1,maxLength=500)),
        ticket_tool("ticket_create_file",["path"],path=string,content=string,draft_id=string),
        ticket_tool("ticket_apply_patch",["path","expected_version"],path=string,expected_version=string,
                    start_line=positive,end_line=positive,old_text=string,new_text=string,draft_id=string),
        ticket_tool("ticket_get_changes",[],path=string,offset=dict(type="integer",minimum=0),
                    limit=dict(positive,maximum=100)),
        ticket_tool("ticket_build",["system","cwd"],system=dict(string,enum=["go","cmake"]),cwd=string,
                    fresh=dict(type="boolean"),mode=dict(string,enum=["default","plugin","test"])),
        ticket_tool("run_isolated_command",["command"],cwd=string,
                    command=dict(string,minLength=1,maxLength=guard.DOC["CommandUnits"])),
        ticket_tool("ticket_read_draft",["path","draft_id"],path=string,draft_id=string,
                    offset=dict(type="integer",minimum=0)),
        ticket_tool("ticket_stage_text",["path","text","kind"],path=string,text=string,previous_id=string,
                    kind=dict(string,enum=["more","file","replacement"])),
        ticket_tool("collaboration_request",["action"],action=dict(string,enum=[
                    "create","deliver","return","sign","reopen","withdraw","ack","resume","sync","archive"]),
                    number=positive,revision=positive,delivery_version=positive,peer=string,title=string,acceptance=string,
                    task_id=string,note=string,root=string,paths=dict(type="array",items=string),
                    path_base=dict(string,enum=["session","project"])),
        inspection_tool(),
    ]
    return {tool["name"]:tool for tool in definitions}


def verify_governed(relay, backend, guard):
    reg = json.loads(relay.policy.read_bytes())
    reg["agents"]["component"]["pinnedContext"].pop("relative_directories")
    reg["agents"]["component"]["pinnedContext"].update(isolated_work_order=True,isolated_executor=True,
                                                       ticket_call_policy=ticket_call_policy())
    relay.policy.write_bytes(encode(reg))
    declared = ticket_declarations(guard)
    check = declared["ticket_checkpoint"]
    choices = check["parameters"]["properties"]["next"]["enum"]
    specs = [check, *(declared[name] for name in (
        "ticket_apply_patch","ticket_read_file","ticket_search_text","ticket_get_changes","ticket_build",
        "ticket_find_files","ticket_list_directory","ticket_read_draft","collaboration_request"))]
    control = {"stage":"act","decision":{"next":"change"}}
    ticket = {"number":1,"revision":2,"kind":"execute","phase":"running"}
    relay.ticket_context = lambda *unused: ({"ticket":ticket,"workflow":workflow_summary(ticket["revision"]),
        "workspace_id":"bound-workspace","activity":{"lookup_control":control,"scope_counts":{}}},{})
    req = {"model":"local","input":[{"type":"compaction","encrypted_content":"restored"}],
           "tools":specs}
    def call(name, marker, args=None):
        return {"type":"function_call","name":name,"call_id":marker,
                "status":"completed","arguments":json.dumps(args or {})}
    good = call("ticket_apply_patch","published-once",dict(path="src/rate.cpp",expected_version="a"*64,
                                                         old_text="v1",new_text="v2"))
    hidden = call("ticket_apply_patch","invalid-attempt-must-never-escape")
    wrong = {**good,"name":"run_isolated_command","namespace":"unrelated","call_id":"forbidden-marker"}
    checkpoint = call("ticket_checkpoint","private-checkpoint-id",{"next":"inspect","reason":"Locate the declaration."})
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
    # No native authorization is present. A second scripted response is a trap for hidden retries.
    def send(planned, receipt=None):
        backend.planned, backend.attempts = list(planned), []
        c = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
        headers = {"Content-Type":"application/json","thread-id":"child"}
        if receipt:
            headers[guard.tool_rejection.HEADER] = receipt
        c.request("POST",relay.route+"/responses",encode({**req,"stream":planned[0][0]=="text/event-stream"}),
                  headers)
        return c
    def exercise(planned, status):
        c = send(planned)
        try:
            response = c.getresponse()
            data = response.read()
            assert response.status == status, (response.status, status, data.decode("utf-8", errors="replace"))
        finally:
            c.close()
        assert len(backend.attempts) == 1, (len(backend.attempts),data[:512])
        assert len(backend.planned) == len(planned) - 1
        assert b"invalid-attempt-must-never-escape" not in data and b"forbidden-marker" not in data
        if status==200:
            assert data==planned[0][1]
        return data
    backend.response_code = 200
    facts = reg["agents"]["component"]["pinnedContext"]
    export_tools = [*specs,declared["ticket_create_file"],declared["run_isolated_command"],declared["ticket_stage_text"]]
    guarded = dict(output_only=True,native_commands=False,output_writable=False,
                   output_directory="D:/project/reports",output_filename="report.md")
    with patch.dict(facts,guarded), patch.dict(control,{},clear=True), patch.dict(
            req,tools=export_tools):
        def menu():
            relay.policy.write_bytes(encode(reg))
            exercise([reply([call("ticket_read_file","read",{"path":"sample"})])],200)
            return {t["name"]:t for t in backend.received["tools"]}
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
        assert published["ticket_stage_text"]["parameters"]["properties"]["kind"]["enum"] == ["more","file"]
        assert published["collaboration_request"]["parameters"]["properties"]["action"]["enum"] == ["deliver"]
        stage = {"kind":"file","path":"reports/report.md","text":"summary"}
        for streaming in (False,True):
            exercise([reply([call("ticket_stage_text","part",dict(stage,kind="more",text="第一段"))],streaming)],200)
            exercise([reply([call("ticket_stage_text","staged",stage)],streaming)],200)
            exercise([reply([call("ticket_create_file","saved",dict(path=stage["path"],content="ok"))],streaming)],200)
            for invalid in (hidden,call("ticket_stage_text","forbidden-marker",dict(stage,kind="replacement")),
                            call("ticket_create_file","forbidden-marker",dict(path="reports/other.md",content="ok")),
                            call("ticket_create_file","forbidden-marker",dict(path="other/report.md",content="ok")),
                            call("collaboration_request","forbidden-marker",dict(action="create"))):
                exercise([reply([invalid],streaming)]*2,400)
        # The protected ticket uses its own grant even though ordinary output
        # is disabled. Test the exact namespace, descendants and owner scope.
        facts.update(output_directory="E:/configured/sub",ticket_output_directory="@output/sub")
        relay.policy.write_bytes(encode(reg))
        path = "@output/sub/report.md"
        def publication(path, **extra):
            return call("ticket_create_file","publish",dict(path=path,content="result",**extra))
        def delivery(path, **extra):
            return call("collaboration_request","deliver",dict(action="deliver",paths=[path],
                                                               path_base="project",**extra))
        for stream in (False,True):
            for item in (publication(path),call("ticket_stage_text","stage",dict(stage,path=path)),
                         call("ticket_stage_text","chunk",dict(stage,path=path,kind="more")),delivery(path)):
                exercise([reply([item],stream)],200)
                assert "@output/" in backend.received["instructions"]
                assert "E:/configured" not in backend.received["instructions"]
            for invalid in (publication("@output/subtle/report.md"),publication("@output/sub/../report.md"),
                            publication("@OUTPUT/sub/report.md"),publication("E:/configured/sub/report.md"),
                            publication(path,root="."),publication("@output/sub/other.md"),
                            delivery("@output/report.md"),delivery(path,root="."),
                            call("ticket_read_file","read-output",dict(path=path)),
                            call("ticket_stage_text","patch-output",dict(stage,path=path,kind="replacement"))):
                exercise([reply([invalid],stream)]*2,400)
        for change in (dict(workspace_mode="private"),dict(ticket_output_directory=None),
                       dict(ticket_output_directory="@output/.."),dict(output_directory=""),
                       dict(verificationOnly=True)):
            with patch.dict(facts,change):
                relay.policy.write_bytes(encode(reg))
                exercise([reply([publication(path)])]*2,400)
        with patch.dict(facts, ticket_output_directory="@output",output_directory="E:/configured",output_filename=""):
            relay.policy.write_bytes(encode(reg))
            exercise([reply([publication(path)])],200)
            exercise([reply([delivery(path)])],200)
        with patch.dict(facts,output_only=False):
            relay.policy.write_bytes(encode(reg))
            exercise([reply([publication(path)])],200)
            exercise([reply([delivery(path,revision=3)])],400)
            exercise([reply([delivery(path,number=2)])],400)
            exercise([reply([dict(good,arguments=json.dumps(dict(path=path,new_text="overwrite")))])],400)
            exercise([reply([call("ticket_read_file","read-output",dict(path=path))])],400)
            exercise([reply([publication("src/internal.txt")])],200)
    relay.policy.write_bytes(encode(reg))
    for stream in (True,False):
        exercise([reply([good],stream)],200)
        exercise([reply([hidden,wrong],stream),reply([good],stream)],400)
        err = exercise([reply([hidden,wrong],stream)]*2,400)
        assert json.loads(err)["error"]["message"] and "output" not in json.loads(err)
    control.update(allow_replan=True,allow_inspection=True,preparatory_read=True)
    read = call("ticket_read_file","read-1",{"path":"src/rate.cpp"})
    exercise([reply([read])],200)
    exercise([reply([read,{**read,"call_id":"read-2"}]),reply([read])],400)
    assert not backend.attempts[0]["parallel_tool_calls"]
    assert "at most one tool call" in backend.attempts[0]["instructions"]
    exercise([reply([checkpoint])],200)
    exercise([reply([checkpoint,good]),reply([good])],400)
    control["allow_inspection"]=False
    exercise([reply([checkpoint]),reply([good])],400)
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
    exercise([fragments('{"path":"unexpected"}',"fc-id"),valid_fragments],400)
    exercise([fragments(done["arguments"],"wrong-id"),valid_fragments],400)
    incomplete = ("text/event-stream",event({"type":"response.output_item.done","item":good}))
    exercise([incomplete],502)
    backend.oversized = b" "*(guard.MAX_GOVERNED_RESPONSE+1)
    backend.rejected_size = threading.Event()
    exercise([("application/json",backend.oversized)],502)
    assert backend.rejected_size.wait(5)
    del backend.oversized, backend.rejected_size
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
        exercise([reply([voluntary],stream)] * 2, 200)
        offered, = backend.attempts
        assert offered.get("tool_choice","auto") == "auto"
        assert check in offered["tools"] and offered["parallel_tool_calls"] is True
        for args in ({"next":"report","reason":" "}, {"next":"deliver","reason":"Report ready."},
                     {"next":"report","reason":"Report ready.","action":"deliver"}):
            invalid = call("ticket_checkpoint","invalid-attempt-must-never-escape",args)
            exercise([reply([invalid],stream),reply([voluntary],stream)],400)
        for invalid_json in ("{", "[]"):
            invalid = {**voluntary, "arguments":invalid_json}
            exercise([reply([invalid],stream),reply([voluntary],stream)],400)
        exercise([reply([voluntary,read],stream)] * 2,400)

    announced = {**voluntary, "id":"fc-checkpoint", "status":"in_progress", "arguments":""}
    broken_arguments = ("text/event-stream", b"".join(event(record) for record in (
        {"type":"response.output_item.added","item":announced},
        {"type":"response.function_call_arguments.done","item_id":"fc-checkpoint","arguments":"{"},
        {"type":"response.completed","response":{"status":"completed","output":[voluntary]}})))
    exercise([broken_arguments,reply([voluntary])],400)

    next_field = check["parameters"]["properties"]["next"]
    next_field["enum"] = ["report"]
    exercise([reply([checkpoint]),reply([voluntary])],400)
    menu = backend.attempts[0]["tools"]
    assert [tool for tool in menu if tool["name"] == "ticket_checkpoint"] == [check]
    exercise([reply([text])],200)
    next_field["enum"] = choices

    control.update(stage="execute",allow_inspection=False)
    exercise([reply([checkpoint]),reply([voluntary])],400)
    menu = backend.attempts[0]["tools"]
    optional, = [tool for tool in menu if tool["name"] == "ticket_checkpoint"]
    assert set(optional["parameters"]["properties"]["next"]["enum"]) == {"change","verify","report"}
    assert backend.attempts[0].get("tool_choice","auto") == "auto"
    exercise([reply([read])],200)
    control.clear()

    # An explicit client tool selection is narrower than the executor's registered capabilities.
    req["tool_choice"] = {"type":"allowed_tools", "mode":"auto", "tools":[
        {"type":"function",  "name":"ticket_read_file"}]}
    exercise([reply([voluntary]),reply([read])],400)
    assert [tool["name"] for tool in backend.attempts[0]["tools"]] == ["ticket_read_file"]
    req["tool_choice"] = "none"
    exercise([reply([voluntary]),reply([text])],400)
    assert backend.attempts[0]["tool_choice"] == "none"
    del req["tool_choice"]

    # A stale executor binding alone does not identify an active assignment.
    with patch.object(relay,"ticket_context",return_value=(None,{})), \
            patch.dict(req,input=[{"role":"user","content":"Inspect the fixture file."}]):
        exercise([reply([voluntary]),reply([read])],400)
        assert all(t["name"] != "ticket_checkpoint" for t in backend.attempts[0]["tools"])

    for registered, stage in ((False,{}), (False,{"stage":"act","decision":{"next":"change"},"allow_replan":True}),
                              (True,{"stage":"act","decision":{"next":"change"},"allow_replan":False})):
        control.clear()
        control.update(stage)
        req["tools"] = specs if registered else specs[1:]
        exercise([reply([voluntary]),reply([good])],400)
        first, = backend.attempts
        assert all(tool["name"] != "ticket_checkpoint" for tool in first["tools"])
        assert "use ticket_checkpoint" not in first["instructions"].lower()
        exercise([reply([voluntary])] * 2,400)
    req["tools"] = specs
    control.clear()
    for stream in (False,True):
        exercise([reply([read],stream)],200)
        published, = backend.attempts
        assert published["parallel_tool_calls"] is True
        assert f'{guard.DOC["WorkspaceBatch"]} distinct, independent read-only queries' in published["instructions"], published["instructions"]
        for partial in (partial_text, partial_read):
            err = exercise([capped_reply(partial,stream), reply([read],stream)],400)
            assert json.loads(err)["error"]["code"] == "max_output_tokens"
        exercise([reply(pair,stream),reply([read],stream)],200)
        exercise([reply(pair,stream)] * 2,200)

    # The provider cannot grant access to an exclusive operation by grouping it with a read.
    with patch.object(relay.counter, "deepseek", True):
        reg["agents"]["component"]["budgetPolicy"] = dict(window=131072,reserve=16384,margin=8)
        relay.policy.write_bytes(encode(reg))
        # SSE framing for a long generation can exceed the short-response buffer.
        mime, wire = reply([read], True)
        with patch.dict(req, max_output_tokens=16384):
            exercise([(mime, b":" + b" " * guard.MAX_GOVERNED_RESPONSE + b"\n\n" + wire)], 200)
        for stream in (False, True):
            for partial in (partial_text, partial_read):
                with patch.dict(req, max_output_tokens=4096):
                    failure = exercise([capped_reply(partial,stream), reply([read],stream)],400)
                error = json.loads(failure)["error"]
                assert error["code"] == "max_output_tokens" and "4096" in error["message"], error
                assert "输入 93452、输出 4096" in error["message"], error
                assert "Inventory so far" not in error["message"]
            exercise([reply(pair,stream)],200)
            exercise([reply([read,good],stream)] * 2,400)
            journal = relay.policy.parent / "provider-usage.jsonl"
            before = len(journal.read_bytes().splitlines()) if journal.exists() else 0
            usage = {"input_tokens":600,"output_tokens":27,"input_tokens_details":{"cached_tokens":256}}
            exercise([reply([read,good],stream,usage),reply([read],stream,usage)],400)
            rows = list(map(json.loads,journal.read_bytes().splitlines()[before:]))
            assert len(rows)==1 and rows[0]["request_id"]
            assert [row["retry"] for row in rows] == [False]
            with patch.object(relay, "limits", (0, 0, 0), create=True):
                rejected = exercise([reply([read,good],stream,usage), reply([read],stream,usage)],400)
                assert "error" in json.loads(rejected) and "output" not in json.loads(rejected)
            assert all((r["input"],r["cached"],r["output"]) == (600,256,27) for r in rows)

    # A native, fully identified turn can regroup a private proposal once.
    # The original, unbound cases above must continue to terminate after one request.
    from CheckNativeToolRecovery import USAGE, frames, packets
    tools = [*specs,declared["rea_inspect"]]
    inspect = call("rea_inspect","inspect-private",{"path":"src/sample.dll"})
    state = dict(ticket=ticket,workflow=workflow_summary(ticket["revision"]),workspace_id="bound-workspace")
    def native(turn, items, expected, receipt=None, cut=False, *, menu=tools, stream=True, snapshot=None,
               transform=None):
        meta = dict(request_kind="turn",thread_id="child",turn_id=turn)
        events = frames(*items)
        if snapshot is not None:
            events[-1]["response"]["output"] = snapshot
        if transform:
            events = transform(events)
        wire = packets(*(events[:-1] if cut else events)) if stream else encode(events[-1]["response"])
        with patch.dict(req,tools=menu,client_metadata={"x-codex-turn-metadata":json.dumps(meta)}):
            c = send([("text/event-stream" if stream else "application/json",wire)],receipt)
            try:
                response = c.getresponse()
                data = response.read()
                token = response.getheader(guard.tool_rejection.HEADER)
            finally:
                c.close()
        assert response.status == expected and bool(token) == (expected == 422), (turn,response.status,data[:300])
        if not receipt or expected in (200,422):
            assert len(backend.attempts)==1 and not backend.planned
            assert "ticket_call_policy" not in str(backend.received)
        if expected == 200:
            assert data == wire
        else:
            assert not any(marker in data for marker in (b"response.output_item",b"inspect-private",b"src/",b"private-proposal"))
            if expected == 422:
                assert json.loads(data)["error"]["code"] == "tool_rejected" and token.encode() not in data
        return token
    with patch.object(relay,"ticket_context",return_value=(state,{})), patch.object(relay.counter,"deepseek",True):
        assert "relative_directories" not in facts
        native("missing-rea-scope",[read,inspect],400)
        facts["relative_directories"] = ["src"]
        relay.policy.write_bytes(encode(reg))
        before = len(journal.read_bytes().splitlines())
        native("read-inspection",[read,inspect],200)
        assert len(backend.attempts)==1 and {"ticket_read_file","rea_inspect"} <= {t["name"] for t in backend.received["tools"]}
        first, = map(json.loads,journal.read_bytes().splitlines()[before:])
        assert first["retry"] is False and first["ticket"] == ticket["number"]
        # Optional native metadata and equivalent JSON spellings may differ.
        # Neither representation may replace a call, change order or alias an ID.
        detailed = dict(inspect,id="detail-item",namespace=None,
                        arguments=json.dumps(json.loads(inspect["arguments"]),indent=2))
        abbreviated = dict(inspect,id=None,status=None)
        native("optional-fields",[detailed,read],200,snapshot=[abbreviated,read])
        native("changed-item",[detailed,read],400,snapshot=[dict(inspect,id="different-item"),read])
        native("changed-arguments",[detailed,read],400,snapshot=[dict(inspect,arguments='{"path":"src/b.dll"}'),read])
        native("changed-order",[detailed,read],400,snapshot=[read,abbreviated])
        native("alias-in-done",[dict(detailed,id=read["call_id"]),read],400,snapshot=[abbreviated,read])
        native("alias-before-regroup",[dict(detailed,id=checkpoint["call_id"]),checkpoint],400,
               snapshot=[abbreviated,checkpoint])
        native("regroup-optional",[detailed,checkpoint],422,snapshot=[abbreviated,checkpoint])
        before = len(journal.read_bytes().splitlines())
        token = native("regroup",[checkpoint,inspect],422)
        native("regroup",[read],200,token)
        assert len(backend.attempts)==1 and "Regroup once" in str(backend.received["input"])
        rows = list(map(json.loads,journal.read_bytes().splitlines()[before:]))
        assert [r["retry"] for r in rows] == [False,True] and rows[0]["task"] == rows[1]["task"]
        native("regroup",[read],400,token)
        assert not backend.attempts
        token = native("again",[inspect,checkpoint],422)
        native("again",[inspect,read],400,token)
        for i, peer in enumerate((dict(good,arguments="{}"), call("ticket_checkpoint","bad-choice",dict(next="deliver",reason="Report ready.")),
                                  call("ticket_build","build",{"system":"go"}),
                                  call("collaboration_request","deliver",{"action":"deliver"}), wrong,
                                  dict(inspect,call_id=read["call_id"]))):
            native(f"invalid-{i}",[read,peer],400)
        for peer in (call("ticket_read_file","escape",{"path":"../outside"}),
                     call("rea_inspect","sibling",dict(path="src2/sample.dll")),
                     call("rea_inspect","compare",dict(view="compare",path="src/a.dll",other="src2/b.dll"))):
            native("scope-"+peer["call_id"],[read,peer],422)
        native("spoof",[inspect,call("ticket_read_file","outside",{"path":"../outside"})],422)
        native("pattern",[inspect,call("ticket_find_files","bad-glob",{"pattern":"../*"})],400)
        find = call("ticket_find_files","implicit-limit",dict(pattern="*.cpp",path="src"))
        same = call("ticket_find_files","explicit-limit",dict(pattern="**/*.cpp",path="src",limit=100))
        token = native("equivalent-pages",[find,same],422)
        native("equivalent-pages",[dict(find,call_id="one-page")],200,token)
        native("distinct-pages",[find,call(find["name"],"larger-page",dict(pattern="*.cpp",path="src",limit=200))],200)
        # A standalone patch needs host evidence. It cannot earn a regroup token.
        native("standalone-patch",[good],200)
        native("exclusive-patch",[read,good],400)
        assert declared["ticket_apply_patch"] in backend.received["tools"]
        conflicting = dict(json.loads(good["arguments"]),start_line=2,end_line=3)
        native("conflicting-patch",[read,call(good["name"],"two-edit-modes",conflicting)],400)
        native("cut",[read,inspect],400,cut=True)
        with patch.object(relay,"limits",(0,0,0),create=True):
            native("zero",[inspect,read],200)
            native("zero-standalone",[inspect,checkpoint],400)
        with patch.object(relay.counter,"deepseek",False), patch.dict(req,parallel_tool_calls=False):
            native("serial",[read,call("ticket_find_files","find",{"pattern":"*.cpp"})],200)
            assert backend.received["parallel_tool_calls"] is False
        with patch.dict(state,workspace_id=""):
            native("unbound",[inspect,read],400)
        token = native("workspace",[checkpoint,inspect],422)
        with patch.dict(state,workspace_id="replaced"):
            native("workspace",[read],400,token)
            assert not backend.attempts
        native("workspace",[read],400,token)
        assert not backend.attempts

        menu = [declared[name] for name in ("ticket_read_file","ticket_create_file","ticket_get_changes",
                                            "ticket_build","ticket_checkpoint")]
        # The same decision is optional only when this turn actually offers it.
        def activity(stage, **fields):
            progress = guard.ticket_module.lookup_progress([],facts["relative_directories"],[])
            return dict(progress,lookup_control=dict(stage=stage,**fields))
        with patch.dict(state,activity=activity("execute",allow_inspection=True)):
            token = native("voluntary",[read,checkpoint],422,menu=menu)
            assert check in backend.received["tools"] and backend.received.get("tool_choice","auto")=="auto"
            native("voluntary",[dict(checkpoint,call_id="chosen-checkpoint")],200,token,menu=menu)
        with patch.dict(state,activity=activity("execute",allow_inspection=False)):
            native("hidden-choice",[read,checkpoint],400,menu=menu)
            choice, = [t for t in backend.received["tools"] if t["name"]=="ticket_checkpoint"]
            assert "inspect" not in choice["parameters"]["properties"]["next"]["enum"]
        with patch.dict(state,activity=activity("checkpoint",allow_inspection=True)):
            token = native("mandatory",[read,checkpoint],422,menu=menu)
            assert backend.received["tool_choice"]=="required" and backend.received["tools"]==[check]
            native("mandatory",[read],400,token,menu=menu)
            assert backend.received["tool_choice"]=="required" and backend.received["tools"]==[check]
        # A change decision permits a preparatory read and a replan. After a
        # read stall, only transitions backed by this turn's tools remain.
        decision = dict(name="ticket_checkpoint",status="completed",call_id="plan-change",decision={"next":"change"})
        changing = guard.ticket_module.lookup_progress([decision],facts["relative_directories"],[])
        stalled = activity("read_stall",consecutive_repeats=2)
        replan = call("ticket_checkpoint","switch",dict(next="verify",reason="Check the current candidate."))
        for turn, progress, options in (("act-change",changing,choices),("read-stall",stalled,["change","verify"])):
            with patch.dict(state,activity=progress):
                token = native(turn,[read,replan],422,menu=menu)
                offered = {t["name"]:t for t in backend.received["tools"]}
                expected = {"ticket_read_file","ticket_checkpoint"}
                if turn=="act-change":
                    expected.add("ticket_create_file")
                assert set(offered)==expected and backend.received["tool_choice"]=="auto"
                assert offered["ticket_checkpoint"]["parameters"]["properties"]["next"]["enum"]==options
                native(turn,[dict(replan,call_id="chosen-verify")],200,token,menu=menu)
        create = call("ticket_create_file","proposed-create",dict(path="src/new.txt",content="private-proposal"))
        changes = call("ticket_get_changes","review-changes",dict(path="src/rate.cpp"))
        menu.extend(declared[name] for name in ("ticket_find_files","ticket_list_directory",
                                                "ticket_search_text","run_isolated_command","rea_inspect"))
        # The host can serialize one operation with independent queries. A
        # checkpoint still needs its own selection even in the same menu.
        build = call("ticket_build","single-build",dict(system="cmake",cwd="src"))
        native("ordinary-build",[build],200,menu=menu)
        build_menu = backend.received["tools"]
        assert any(t["name"]==build["name"] for t in build_menu)
        native("mixed-build",[read,build],200,menu=menu)
        token = native("choose-build",[checkpoint,build],422,menu=menu)
        native("choose-build",[dict(build,call_id="chosen-build")],200,token,menu=menu)
        shell = call("run_isolated_command","proposed-command",dict(command="printf private-proposal",cwd="src"))
        lookups = [call("ticket_find_files",f"find-{i}",dict(pattern=pattern,path="src"))
                   for i,pattern in enumerate(("*.h","*.cpp","*.md"))]
        lookups += [call("ticket_list_directory",f"list-{i}",dict(path=path))
                    for i,path in enumerate(("src","src/include"))]
        native("independent-lookups",lookups,200,menu=menu)
        missing_peer = call("rea_inspect","incomplete-comparison",dict(path="src/sample.dll",view="compare"))
        bad_page = call("ticket_read_file","bad-page",dict(path="src/sample.txt",start_line=0))
        for stream in (False,True):
            for item in (missing_peer,bad_page):
                turn = f"arguments-{item['call_id']}-{stream}"
                for suffix,items in (("single",[item]),("reads",[item,find])):
                    native(turn+suffix,items,200,menu=menu,stream=stream)
                for operation in (create,shell):
                    native(turn+operation["name"],[item,operation],400,menu=menu,stream=stream)
            escaped = dict(missing_peer,arguments=json.dumps(dict(path="src2/sample.dll",view="compare")))
            native(f"bad-scope-{stream}",[escaped,find],422 if stream else 400,menu=menu,stream=stream)
        history = []
        for n in range(9):
            previous = call("ticket_read_file",f"prior-{n}",dict(path=f"src/previous-{n}.txt"))
            previous["id"] = f"existing-item-{n}"
            history.extend([previous,dict(type="function_call_output",call_id=previous["call_id"],output=f"excerpt {n}")])
        def check_history():
            assert [(i["type"],i["call_id"]) for i in backend.received["input"] if "call_id" in i] == [
                (i["type"],i["call_id"]) for i in history]
        del facts["relative_directories"]
        relay.policy.write_bytes(encode(reg))
        native("missing-scope",[read,create],400,menu=menu)
        for turn, proposed, scope in (("read-create",[read,create],"."),
                                      ("command-first",[shell,*lookups],"."),
                                      ("command-last",[*lookups,shell],"src"),
                                      ("inspection-first",[inspect,*lookups],"."),
                                      ("inspection-last",[*lookups,inspect],"src"),
                                      ("changes-read",[changes,read],"src")):
            facts["relative_directories"] = [scope]
            relay.policy.write_bytes(encode(reg))
            proposed = [dict(item,id=f"item-{n}") for n,item in enumerate(proposed)]
            for stream in (False,True):
                before = len(journal.read_bytes().splitlines())
                # The unpriced provider only journals when a limit is active.
                # Disable retries on both routes and require a single settlement.
                with patch.dict(req,input=[*req["input"],*history],parallel_tool_calls=False), \
                        patch.object(relay,"limits",(0,0,0),create=True), \
                        patch.object(relay.counter,"deepseek",stream):
                    native(f"{turn}-{stream}",proposed,200,menu=menu,stream=stream)
                    check_history()
                    assert backend.received["parallel_tool_calls"] is False
                    rule = backend.received["instructions"].splitlines()[-1]
                    assert f"{guard.DOC['WorkspaceBatch']} calls total" in rule and all(item["name"] in rule for item in proposed),rule
                    assert "ticket_checkpoint" not in rule and "ticket_apply_patch" not in rule
                row, = map(json.loads,journal.read_bytes().splitlines()[before:])
                assert row["retry"] is False and row["ticket"] == ticket["number"]
                assert (row["input"],row["output"]) == (USAGE["input_tokens"],USAGE["output_tokens"])
        for turn, proposed, scope, chosen in (
                ("choose-create",[checkpoint,create],".",dict(create,call_id="selected-create")),
                ("choose-command",[shell,*lookups,checkpoint],".",dict(shell,call_id="selected-command")),
                ("choose-read",[build,shell],"src",dict(read,call_id="selected-read")),
                ("changes-create",[changes,create],"src",dict(build,call_id="selected-build"))):
            facts["relative_directories"] = [scope]
            relay.policy.write_bytes(encode(reg))
            before = len(journal.read_bytes().splitlines())
            with patch.dict(req,input=[*req["input"],*history]):
                with patch.object(guard,"event",wraps=guard.event) as events:
                    token = native(turn,proposed,422,menu=menu)
                check_history()
                counts = Counter(item["name"] for item in proposed)
                assert counts.keys() <= {t["name"] for t in backend.received["tools"]}
                rejected, = [e.kwargs for e in events.call_args_list if e.kwargs.get("kind")=="tool_validation"]
                assert rejected["released"] is False and rejected["stage"]=="execute"
                assert rejected["toolCounts"] == counts
                private = ["src/","private-proposal","*.cpp",token,*(i["call_id"] for i in proposed)]
                assert not any(value in str(rejected) for value in private)
                native(turn,[chosen],200,token,menu=menu)
                check_history()
                assert "Regroup once" in str(backend.received["input"])
                assert backend.received["tools"]==build_menu
                assert backend.received["parallel_tool_calls"] is False
                if turn=="choose-create":
                    native(turn,[chosen],400,token,menu=menu)
                    assert not backend.attempts
            rows = list(map(json.loads,journal.read_bytes().splitlines()[before:]))
            assert [r["retry"] for r in rows]==[False,True] and rows[0]["task"]==rows[1]["task"]
            assert rows[0]["request_id"]==rejected["requestId"]!=rows[1]["request_id"]
            assert all(r["ticket"]==ticket["number"] for r in rows)
            assert all((r["input"],r["output"])==(USAGE["input_tokens"],USAGE["output_tokens"]) for r in rows)

        # Leave the narrower src grant active for the authorization boundaries.
        native("two-operations-json",[shell,build],400,menu=menu,stream=False)
        for index, proposal in enumerate(([shell,*lookups],[inspect],[inspect,*lookups],lookups,[shell])):
            with patch.object(relay,"ticket_context",side_effect=[(state,{}),(dict(state,workspace_id="other"),{})]):
                native(f"workspace-revoked-{index}",proposal,400,menu=menu)
        token = native("revoked-correction",[checkpoint,inspect],422,menu=menu)
        with patch.object(relay,"ticket_context",side_effect=[(state,{}),(dict(state,superseded=True),{})]):
            native("revoked-correction",[inspect],400,token,menu=menu)
            assert len(backend.attempts)==1
        compare = call(inspect["name"],"paired",dict(view="compare",path="src/a.dll",other="src/New.txt"))
        for index, proposal in enumerate(([compare,create],[create,compare])):
            native(f"paired-dependency-{index}",proposal,422,menu=menu)
        outside = call(inspect["name"],"outside-inspection",dict(path="src2/x.dll"))
        token = native("standalone-outside",[outside],422,menu=menu)
        native("standalone-outside",[dict(outside,call_id="new-identity")],400,token,menu=menu)
        native("query-outside",[*lookups,outside],422,menu=menu)
        wrong_root = call(inspect["name"],"paired-outside",dict(view="compare",path="src/a.dll",other="SRC/New.txt"))
        native("paired-wrong-root",[wrong_root,create],422,menu=menu)
        with patch.dict(state,workflow=workflow_summary(2,denied_tools=[inspect["name"]])):
            native("hidden-inspection",[inspect,*lookups],422,menu=menu)
            assert inspect["name"] not in {t["name"] for t in backend.received["tools"]}
        with patch.dict(facts["ticket_call_policy"],{inspect["name"]:"single"}):
            relay.policy.write_bytes(encode(reg))
            native("narrowed-inspection",[inspect,*lookups],422,menu=menu)
        relay.policy.write_bytes(encode(reg))
        native("outside-scope",[read,call(create["name"],"sibling",dict(path="src2/new.txt",content="x"))],422,menu=menu)
        # Reporting a blocker without a call is also a valid final response.
        blocker = dict(text,status="completed",content=[dict(type="output_text",text="Missing the source specification. No files were changed.")])
        regroup = [read,checkpoint]
        token = native("report-blocker",regroup,422,menu=menu)
        native("report-blocker",[blocker],200,token,menu=menu)
        assert backend.received["parallel_tool_calls"] is False
        assert backend.received.get("tool_choice","auto")=="auto"
        guidance = str(backend.received["input"])
        assert "Regroup once" in guidance and "report the blocker" in guidance and "at most one" in guidance
        # A legal read pair on a fresh turn is still not a single corrected action.
        sibling_pair = [read,call(read["name"],"sibling-read",dict(path="src2/rate.cpp"))]
        native("ordinary-pair",sibling_pair,200,menu=menu)
        # Keep the authorized menu fixed. Regrouping and reselecting after
        # an out-of-scope proposal must consume exactly the same one-shot grant.
        escaped = call(read["name"],"outside-project",dict(path="../outside"))
        for reason, rejected in (("group",regroup),("scope",[escaped])):
            for count, replacement in ((0,[blocker]),(1,[find]),(2,lookups[:2]),(6,[shell,*lookups])):
                turn = f"single-selection-{reason}-{count}"
                token = native(turn,rejected,422,menu=menu)
                native(turn,replacement,200 if count <= 1 else 400,token,menu=menu)
                assert len(backend.attempts)==1
                native(turn,[find],400,token,menu=menu)
                assert not backend.attempts
        # The final snapshot is not an executable tool event. A response with
        # usage must still be billed exactly once even when dispatch is denied.
        for damage, transform in (("missing",lambda events: [events[0],events[-1]]),
                                  ("duplicate",lambda events: [events[0],events[1],*events[1:]]),
                                  ("late",lambda events: [events[0],events[-1],*events[1:-1]])):
            for items in ([read],[shell],lookups[:2]):
                before = len(journal.read_bytes().splitlines())
                native(f"done-{damage}-{items[0]['name']}",items,400,menu=menu,transform=transform)
                row, = map(json.loads,journal.read_bytes().splitlines()[before:])
                assert (row["input"],row["output"],row["retry"]) == (USAGE["input_tokens"],USAGE["output_tokens"],False)
        for turn, retry in (("still-batched",sibling_pair),("mixed-again",[shell,*lookups])):
            token = native(turn,[*lookups,shell,checkpoint],422,menu=menu)
            native(turn,retry,400,token,menu=menu)
            assert len(backend.attempts)==1
            if turn=="mixed-again":
                native(turn,[read],400,token,menu=menu)
                assert not backend.attempts
        with patch.object(relay,"limits",(0,0,0),create=True):
            native("no-retry",regroup,400,menu=menu)
            native("no-retry-needed",[read,create],200,menu=menu)
        with patch.dict(state,workspace_id=""):
            native("no-workspace",[read,create],400,menu=menu)
        token = native("expired",regroup,422,menu=menu)
        with patch.object(relay.corrections,"TTL",0):
            native("expired",[read],400,token,menu=menu)
            assert not backend.attempts
        token = native("revised",regroup,422,menu=menu)
        with patch.dict(state,ticket=dict(ticket,revision=3),workflow=workflow_summary(3)):
            native("revised",[read],400,token,menu=menu)
            assert not backend.attempts
        token = native("policy-change",[checkpoint,shell],422,menu=menu)
        with patch.dict(facts["ticket_call_policy"],run_isolated_command="exclusive"):
            relay.policy.write_bytes(encode(reg))
            native("policy-change",[read],400,token,menu=menu)
            assert not backend.attempts
            native("exclusive",[read,shell],400,menu=menu)
        relay.policy.write_bytes(encode(reg))
        native("policy-change",[read],400,token,menu=menu)
        assert not backend.attempts
        with patch.dict(req,input=[*req["input"],*history]):
            reported = dict(shell,call_id=history[0]["call_id"])
            native("prior-call",[read,reported],400,menu=menu)
            for turn, replacement in (
                    ("reused-call",reported),
                    ("reused-item",dict(shell,id=history[0]["id"],call_id="new-call")),
                    ("empty-command",call(shell["name"],"empty",{})),
                    ("outside-cwd",call(shell["name"],"outside",dict(command="pwd",cwd="src2")))):
                token = native(turn,[checkpoint,shell],422,menu=menu)
                native(turn,[replacement],400,token,menu=menu)
                assert len(backend.attempts)==1 and not backend.planned
        prior = call(shell["name"],"executed",dict(command="pwd"))
        receipt = dict(type="function_call_output",call_id=prior["call_id"],output="done")
        renamed = call(shell["name"],"another-id",dict(command="pwd",cwd="src",public_note="Review the result."))
        with patch.dict(req,input=[*req["input"],prior,receipt]):
            for stream in (False,True):
                native(f"repeated-single-command-{stream}",[renamed],400,menu=menu,stream=stream)
            native("already-executed",[read,renamed],400,menu=menu)
            native("already-executed-json",[renamed,*lookups],400,menu=menu,stream=False)
            token = native("executed-retry",[checkpoint,shell],422,menu=menu)
            native("executed-retry",[renamed],400,token,menu=menu)
            assert len(backend.attempts)==1
            invalid_choice = dict(checkpoint,arguments=json.dumps(dict(next="inspect",reason=" ")))
            token = native("selection-retry",[invalid_choice],422,menu=menu)
            native("selection-retry",[renamed],400,token,menu=menu)
            assert len(backend.attempts)==1
        previous_build = call("ticket_build","prior-build",dict(system="cmake",cwd="src",fresh=True))
        with patch.dict(req,input=[*req["input"],previous_build,dict(receipt,call_id="prior-build")]):
            for stream in (False,True):
                for fresh in ({},{"fresh":True}):
                    repeat = call("ticket_build","another-build",dict(system="cmake",cwd="src",**fresh))
                    for items in ([repeat],[repeat,find]):
                        native(f"repeat-build-{stream}-{len(fresh)}-{len(items)}",items,400,menu=menu,stream=stream)
        origin = dict(thread_id="child",turn_id="earlier")
        with patch.dict(req,input=[*req["input"],dict(prior,internal_chat_message_metadata_passthrough=origin),receipt]):
            native("later",[read,renamed],200,menu=menu)
        # Compaction can hide the original call. Only a later host-confirmed
        # source edit with the same live hash can invalidate a build receipt.
        submitted = {item["call_id"]:guard.ticket_module.process_key(item["name"],json.loads(item["arguments"]))
                     for item in (prior,build)}
        evidence = dict(submitted=submitted)
        repeat = dict(build,call_id="rebuilt")
        with patch.object(relay,"ticket_context",return_value=(state,evidence)):
            native("same-source",[repeat,find],400,menu=menu)
            source = relay.policy.parent / "candidate.txt"
            source.write_bytes(b"new candidate")
            evidence.update(rebuild={build["call_id"]},changed_source=(
                source.parent,source.name,guard.ticket_module.digest(source.read_bytes())))
            native("changed-source",[repeat,find],200,menu=menu)
            native("command-still-used",[renamed,find],400,menu=menu)
            source.write_bytes(b"unconfirmed")
            native("source-mismatch",[repeat,find],400,menu=menu)
        with patch.dict(state,workflow=workflow_summary(2,denied_tools=["ticket_create_file"])):
            token = native("denied",[read,create],422,menu=menu)
            native("denied",[create],400,token,menu=menu)
            assert "ticket_create_file" not in {t["name"] for t in backend.received["tools"]}
        native("undeclared",[read,create],422,menu=[menu[0]])
        native("no-schema",[read,create],400,menu=[menu[0],dict(type="function",name=create["name"])])
        native("partial",[read,create],400,cut=True,menu=menu)
        for n, args in enumerate((dict(path="../out",content="x"),dict(path="@output/out",content="x"))):
            native(f"creation-scope-{n}",[read,call(create["name"],"bad-create",args)],422,menu=menu)
        for n, args in enumerate((dict(path="src/new",content=42),dict(path="src/new",content="x",root="other"),
                                  dict(content="x"),dict(path="src/new"))):
            native(f"bad-create-{n}",[read,call(create["name"],"bad-create",args)],400,menu=menu)
        with patch.dict(state,workflow=workflow_summary(2,verificationOnly=True)):
            test = call("ticket_build","test-only",dict(system="go",cwd="src",mode="test"))
            native("test-only",[test],200,menu=menu)
            native("mixed-test",[read,test],400,menu=menu)
        del facts["relative_directories"]
        relay.policy.write_bytes(encode(reg))

    for provider in ("deepseek", "basalt"):
        with patch.multiple(relay.counter, deepseek=provider == "deepseek", provider=provider, create=True):
            # Host activity changes every round. The history before the latest receipt
            # must stay reusable without inserting a new user turn into a tool sequence.
            history = [read, {"type":"function_call_output","call_id":read["call_id"],"output":"first evidence"},
                       search, {"type":"function_call_output","call_id":search["call_id"],"output":"second evidence"}]
            samples = []
            for count in (1,2):
                state = {"ticket":ticket,"workflow":workflow_summary(ticket["revision"]),"workspace_id":"bound-workspace",
                         "activity":{"scope_counts":{},"completed_lookups":count}}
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

    il = {"ok":True,"view":"il","path":"src/demo.dll","offset":64,"method":"0x06000003","truncated":False,
          "items":[f"IL_{i:04x}: ldc.i4.1" for i in range(64,84)]}
    diff = dict(il,view="compare",other="src/new.dll",cache_hit=False)
    del diff["method"]
    for raw in (il, diff):
        receipt = dict(type="function_call_output",call_id="inspect-il",output=json.dumps(raw))
        with patch.dict(req,input=[call("rea_inspect","inspect-il",{"path":raw["path"]}),receipt]):
            exercise([reply([read])],200)
            assert backend.attempts[0]["input"][-1]==receipt

    control.update(stage="act",decision={"next":"inspect"},allow_inspection=True,allow_replan=True)
    pages = [call("ticket_read_file", f"page-{i}", {"path":"src/ledger", "start_line":i, "line_count":1})
             for i in range(1,4)]
    batch = [*pair, search, call("ticket_find_files","find",{"pattern":"*.cfg"}),
             call("ticket_list_directory","list",{"path":"src"}), *pages]
    invalid_lead = {**read,"call_id":"invalid-attempt-must-never-escape"}
    build = call("ticket_build","build-in-batch",{"system":"cmake","cwd":"src"})
    for stream in (False,True):
        exercise([reply(pair,stream)] * 2,200)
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
        exercise([reply([invalid_lead,hidden],stream),reply(batch,stream)],400)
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
        assert len(backend.attempts) == 1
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
            data = exercise(responses,status)
        checks = [entry.kwargs for entry in events.call_args_list if entry.kwargs.get("kind") == "tool_validation"]
        assert len(checks)==len(rejected), checks
        assert all(check["released"] is False and "reason" in check["decision"] for check in checks), checks
        assert json.loads(data)["error"]["message"] and b"response.output_item" not in data
    valid = call("ticket_checkpoint","chosen",{"next":"change","reason":"Evidence includes the complete source."})
    exercise([reply([valid])],200)
    exercise([reply([valid,valid]),reply([valid])],400)
    report = call("ticket_checkpoint", "inventory-limit", {
        "next":"report", "reason":"Two entries verified; remaining owners are unknown.",
        "public_note":"Reporting the extent of the inventory."})
    for stream in (False,True):
        error = json.loads(exercise([reply([checkpoint],stream),reply([report],stream)],400))["error"]["message"]
        first, = backend.attempts
        menu, = first["tools"]
        props = menu["parameters"]["properties"]
        assert set(props["next"]["enum"]) == {"change","verify","report"}
        assert props["reason"] == check["parameters"]["properties"]["reason"]
        assert "If a particular fact is missing, choose inspect" not in first["instructions"], first["instructions"]
        assert all(option in error for option in ["next", "inspect", *props["next"]["enum"]]), error
        for selection, expected in (({}, "缺失"), ({"next":None}, "null"), ({"next":[]}, "list"),
                                    ({"next":"sk-private-fixture"}, "长度")):
            bad_next = call("ticket_checkpoint","invalid-attempt-must-never-escape",{**selection, "reason":"Review."})
            data = exercise([reply([bad_next],stream),reply([report],stream)],400)
            assert expected in json.loads(data)["error"]["message"] and b"sk-private-fixture" not in data
        for reason in (" ", "x" * 501, "\U0001f4c1" * 251):
            bad_reason = call("ticket_checkpoint","invalid-attempt-must-never-escape",{"next":"report","reason":reason})
            result = exercise([reply([bad_reason],stream),reply([report],stream)],400)
            error = json.loads(result)["error"]["message"]
            assert "reason" in error and "500" in error, error
        at_limit = call("ticket_checkpoint","limit",{"next":"report","reason":"x"*500})
        exercise([reply([at_limit],stream)],200)

    # Intersect the current gate with the tools supplied by this caller.
    # A one-choice menu still requires an explicit selection.
    check["parameters"]["properties"]["next"]["enum"] = ["inspect","report"]
    for stream in (False,True):
        for items in ([valid],[]):
            exercise([reply(items,stream)] * 2,400)
            menu, = backend.attempts[0]["tools"]
            assert menu["parameters"]["properties"]["next"]["enum"] == ["report"]
        exercise([reply([report],stream)],200)


if __name__ == "__main__":
    main()
