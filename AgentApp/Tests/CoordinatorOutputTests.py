"""Verify which upstream Responses items actually reach a project coordinator's HTTP client."""
import http.client
import importlib.util
import json
import select
import sys
import tempfile
import threading
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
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
            mime, body = self.server.planned.pop(0)
        else:
            mime, body = self.server.reply
        self.send_response(getattr(self.server,"response_code",200))
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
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
                           "tools": tools, "stream": stream}), {"Content-Type": "application/json", "thread-id": "thread"})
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
        {"type": "local_shell_call", "action": {"type": "exec", "command": ["noop"]}},
        {"type": "custom_tool_call", "name": "apply_patch", "input": ""},
        {"type": "function_call_output", "name": "gamesprout_collaboration_event", "output": "{}"},
        {"type": "function_call", "namespace": ns, "name": "unregistered_function"},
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
    spec = importlib.util.spec_from_file_location("budget_guard", sys.argv[1])
    guard = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(guard)
    with tempfile.TemporaryDirectory() as temporary, ThreadingHTTPServer(("127.0.0.1", 0), Upstream) as backend, \
            ThreadingHTTPServer(("127.0.0.1", 0), guard.Handler) as relay:
        lead = {**agent_facts("lead", "project"), "agent_role": "project_lead", "session_id": "lead"}
        relay.route = "/private/v1"
        relay.upstream = urlsplit(f"http://127.0.0.1:{backend.server_port}/v1")
        relay.policy = Path(temporary, "sessions.json")
        relay.policy.write_bytes(encode({
            "agents": {"lead": {"target": 0, "project": "project", "thread": "thread", "pinnedContext": lead}},
            "projectSessions": {"project": [{"id": "lead"}, {"id": "component"}]},
        }))
        relay.admission = guard.LocalAdmission()
        with running(backend), running(relay):
            verify(relay, backend)
            verify_isolation(relay, backend)
            verify_governed(relay, backend, guard)


def verify_isolation(relay, backend):
    schema = lambda name: {"type": "function", "name": name}
    ns = "mcp__gamesprout_project"
    workspace = ["run_isolated_command", "ticket_list_directory", "ticket_find_files", "ticket_search_text",
                 "ticket_read_file", "ticket_create_file", "ticket_apply_patch", "ticket_get_changes", "ticket_build"]
    workspace_definitions = [schema(name) for name in workspace]
    definitions = [{"type":"namespace", "name":ns, "tools":[*workspace_definitions,schema("delegate_tasks"),schema("collaboration_inbox")]},
                   {"type":"function","name":"exec_command"}, {"type":"custom","name":"apply_patch"}]
    registry = json.loads(relay.policy.read_bytes())
    component = {**agent_facts("component","project"),"session_id":"component","agent_role":"component_lead"}
    registry["agents"]["component"] = {"target":0,"project":"project","thread":"child"}
    for isolated, executor in ((True, True), (True, False), (False, False)):
        registry["agents"]["component"]["pinnedContext"] = {**component,"isolated_work_order":isolated,"isolated_executor":executor}
        relay.policy.write_bytes(encode(registry))
        probes = [(ns, name, executor, 200) for name in workspace] if isolated else [("","exec_command",True,200)]
        if isolated:
            probes += [("","exec_command",False,200), (ns,"delegate_tasks",False,201),
                       (ns,"ticket_create_file",executor,201), (ns,"ticket_apply_patch",executor,201)]
        for namespace, tool, allowed, status in probes:
            backend.response_code = status
            output = {"type":"function_call","name":tool,"namespace":namespace,"call_id":"id","arguments":"{}"}
            body = encode({"status":"completed","output":[output]})
            backend.reply = ("application/json",body)
            client = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
            try:
                client.request("POST","/private/v1/responses",encode({"model":"local","input":"work","tools":definitions}),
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
                assert schema("exec_command") in advertised and all(name not in str(advertised) for name in workspace)
            assert (response.status == status and result == body) if allowed else response.status >= 400, result


def verify_governed(relay, backend, guard):
    ns = "mcp__gamesprout_project"
    reg = json.loads(relay.policy.read_bytes())
    reg["agents"]["component"]["pinnedContext"].update(isolated_work_order=True,isolated_executor=True)
    relay.policy.write_bytes(encode(reg))
    choices = ["change","inspect","verify","report"]
    check = {"type":"function","name":"ticket_checkpoint","parameters":{"properties":{"next":{"enum":choices}}}}
    specs = [check, *({"type":"function","name":"ticket_"+tool} for tool in ("apply_patch","read_file","search_text"))]
    control = {"stage":"act","decision":{"next":"change"}}
    ticket = {"number":1,"revision":2,"kind":"execute"}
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
    def reply(items, stream=True):
        result = {"status":"completed","output":items}
        if not stream:
            return "application/json",encode(result)
        body = b": heartbeat\n\n"
        for item in items:
            for phase in ("added","done"):
                body += event({"type":"response.output_item."+phase,"item":item})
        return "text/event-stream",body+event({"type":"response.completed","response":result})+b"data: [DONE]\n\n"
    def send(planned):
        backend.planned, backend.attempts = list(planned), []
        c = http.client.HTTPConnection("127.0.0.1",relay.server_port,timeout=5)
        c.request("POST",relay.route+"/responses",encode({**req,"stream":planned[0][0]=="text/event-stream"}),
                  {"Content-Type":"application/json","thread-id":"child"})
        return c
    def exercise(planned, status):
        c = send(planned)
        try:
            response = c.getresponse()
            data = response.read()
            assert response.status == status, data
        finally:
            c.close()
        assert len(backend.attempts)==len(planned) and not backend.planned
        assert b"invalid-attempt-must-never-escape" not in data and b"forbidden-marker" not in data
        if len(planned)==2:
            assert backend.attempts[0]["tools"] == backend.attempts[1]["tools"]
            assert backend.attempts[0]["input"] == backend.attempts[1]["input"]
            assert "before execution" in backend.attempts[1]["instructions"]
        if status==200:
            assert data==planned[-1][1]
        return data
    backend.response_code = 200
    for stream in (True,False):
        exercise([reply([good],stream)],200)
        exercise([reply([hidden,wrong],stream),reply([good],stream)],200)
        err = exercise([reply([hidden,wrong],stream)]*2,422)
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
    exercise([reply([checkpoint]),reply([good])],200)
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
    # Reproduce the two independent reads of the implementation and its host
    # config that the model requested together after choosing inspection.
    control.clear()
    control.update(stage="act",decision={"next":"inspect"},allow_inspection=True,allow_replan=True)
    pair = [read,call("ticket_read_file","read-config",{"path":"src/host.cfg"})]
    search = call("ticket_search_text","references",{"query":"Rate"})
    for stream in (False,True):
        exercise([reply(pair,stream)],200)
        assert backend.attempts[0]["parallel_tool_calls"]
        exercise([reply([*pair,search],stream)],200)
        exercise([reply([read,checkpoint],stream),reply(pair,stream)],200)
        exercise([reply([read,hidden],stream),reply(pair,stream)],200)
        oversized = [call("ticket_read_file",f"p{i}",{"path":f"src/{i}"}) for i in range(guard.MAX_INSPECT_CALLS+1)]
        exercise([reply(oversized,stream),reply(pair,stream)],200)
        assert f"up to {guard.MAX_INSPECT_CALLS} independent read-only queries" in backend.attempts[1]["instructions"]
    control.clear()
    control.update(stage="checkpoint",allow_inspection=False)
    valid = call("ticket_checkpoint","chosen",{"next":"change","reason":"Evidence includes the complete source."})
    exercise([reply([checkpoint]),reply([valid])],200)
    exercise([reply([valid,valid]),reply([valid])],200)


if __name__ == "__main__":
    main()
