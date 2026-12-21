"""Send restored native work orders through the real relay with durable tool receipts."""
from contextlib import contextmanager
import hashlib
import http.client
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from http.server import ThreadingHTTPServer
from urllib.parse import urlsplit

from BudgetRelayTests import workflow_summary, Backend, agent_facts, count, encode, read_facts, request, ticket_call_policy


def fixture_path(path):
    # Seed long files the same way Qt can, independently of the relay under test.
    if os.name == "nt":
        value = str(path)
        if value.startswith("\\\\?\\"):
            return path
        return Path("\\\\?\\UNC\\" + value[2:] if value.startswith("\\\\") else "\\\\?\\" + value)
    return path


def save(path, value, *, create_parent=True):
    if (path.parent.name == "collaborations" and isinstance(value,dict) and value.get("events")
            and "workflowSummary" not in value):
        value = dict(value,workflowSummary=workflow_summary(len(value["events"])))
    path = fixture_path(path)
    if create_parent:
        path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(encode(value))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def publish_build_inputs(directory, workspace, workspace_id, revision, session, thread, turn, key, target):
    """Write the supervisor's bound input proof for a small, unfiltered fixture project."""
    base = fixture_path(workspace)
    files = {p.relative_to(base).as_posix():digest(p.read_bytes()) for p in base.rglob("*") if p.is_file()}
    assert files
    candidate = digest(json.dumps(sorted(files.items()),separators=(",",":")).encode())
    execution = digest(json.dumps([session,thread,turn,key],separators=(",",":"),ensure_ascii=False).encode())
    save(directory/f"build-inputs-{revision}.json",dict(workspaceId=workspace_id,revision=revision,
         root=str(workspace),callId=key,execution=execution,system=target["system"],mode=target.get("mode","default"),
         cwd=target["cwd"],candidate=candidate,files=files,reused=False,originalCallId=key,evidenceKind="executed",
         source_read_only=target.get("mode")=="test"))
    return candidate


class ReceiptManifest:
    def __init__(self, root, project, actor, number, revision, workspace):
        self.path = root / "workspaces" / digest(project.encode()) / "tickets" / str(number) / f"receipts-{revision}.json"
        self.header = dict(version=1, project=project, session=actor, number=number, revision=revision,
                           workspaceId=workspace)
        self.entries = {}
        self.running = set()
        self.publish()

    def publish(self):
        refs = [dict(id=k,sha256=v) for k,v in self.entries.items() if k not in self.running]
        header = self.header
        split = len(refs) // 256 * 256
        for first in range(0,split,256):
            raw = encode(dict(header,items=refs[first:first+256]))
            previous = digest(raw)
            page = fixture_path(self.path.with_name(f"{self.path.stem}-{previous}.json"))
            if not page.exists():
                page.write_bytes(raw)
            header = dict(self.header,previous=previous)
        live = [dict(id=k,sha256=v) for k,v in self.entries.items() if k in self.running]
        save(self.path, dict(header,items=refs[split:]+live))

    @staticmethod
    def entry(path):
        return path.stem, digest(fixture_path(path).read_bytes())

    def add(self, path, publish=True):
        stem, checksum = self.entry(path)
        self.entries[stem] = checksum
        self.running.discard(stem)
        if json.loads(fixture_path(path).read_bytes()).get("status") == "running":
            self.running.add(stem)
        if publish:
            self.publish()


def publish_origin(root, project, requester, origin, numbers):
    key = json.dumps([project, requester, origin["thread"], origin["turn"]], ensure_ascii=False, separators=(",",":"))
    path = root / "collaboration-origins" / (digest(key.encode()) + ".json")
    save(path, dict(version=1, project=project, requester=requester, thread=origin["thread"],
                    turn=origin["turn"], numbers=numbers))
    return path


@contextmanager
def relay_process(script, root, backend):
    url = f"http://127.0.0.1:{backend.server_port}/v1"
    with subprocess.Popen([sys.executable,"-B",str(script),str(root/"budget/policy.json")], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, env={**os.environ,"AGENTAPP_QWEN_BASE_URL":url}) as proc:
        endpoint = urlsplit(json.loads(proc.stdout.readline())["endpoint"])
        # AgentApp normally consumes the relay's request telemetry throughout the turn.
        output = threading.Thread(target=proc.stdout.read, daemon=True)
        output.start()
        try:
            yield endpoint
        finally:
            proc.stdin.close()
            proc.wait(timeout=8)
            output.join(timeout=2)


def host_lookup(endpoint, payload, thread, stream, terminal=False):
    connection = http.client.HTTPConnection(endpoint.hostname,endpoint.port,timeout=5)
    try:
        connection.request("POST",endpoint.path+"/responses",encode({**payload,"stream":stream}),
                           {"Content-Type":"application/json","thread-id":thread})
        response = connection.getresponse()
        data = response.read()
        assert response.status == 200, data
        if stream:
            events = [json.loads(line[6:]) for line in data.splitlines() if line.startswith(b"data: {")]
            types = ["response.created","response.completed"] if terminal else ["response.created","response.output_item.added",
                "response.function_call_arguments.delta","response.function_call_arguments.done","response.output_item.done","response.completed"]
            assert [r["sequence_number"] for r in events] == list(range(len(types)))
            assert [r["type"] for r in events] == types and data.endswith(b"data: [DONE]\n\n")
            result = events[-1]["response"]
            if not terminal:
                assert events[-2]["item"] == result["output"][0]
                assert events[2]["delta"] == result["output"][0]["arguments"]
        else:
            result = json.loads(data)
        if terminal:
            assert result["output"]==[] and result["status"]=="completed" and result["end_turn"] is True
            assert result["usage"]==dict(input_tokens=0,output_tokens=0,total_tokens=0)
            return result["id"]
        item, = result["output"]
        assert item["type"]=="function_call" and item["status"]=="completed"
        assert result["usage"]["total_tokens"] == 0 and result["status"]=="completed"
        return item
    finally:
        connection.close()


def inspection_tool():
    from ReaInspection import inspection_views
    return {"type":"function","name":"rea_inspect","parameters":{
        "type":"object","required":[],"additionalProperties":False,"properties":{
            "path":{"type":"string"},"other":{"type":"string"},
            "view":{"type":"string","enum":sorted(inspection_views()),"default":"overview"},
            "method":{"type":"string","pattern":"^0x06[0-9a-fA-F]{6}$"},
            "expected_sha256":{"type":"string","pattern":"^[a-f0-9]{64}$","maxLength":64},
            "offset":{"type":"integer","minimum":0,"maximum":33554432},
            "query":{"type":"string","maxLength":128},
            "limit":{"type":"integer","minimum":1,"default":20,
                     "description":"Requested page size. Defaults to 20. The host returns at most 64 per call."},
            "public_note":{"type":"string","maxLength":240}}}}


def inspection_stream(ep, backend, payload, thread, item):
    # A direct session can already have streamed text when the tool arguments arrive.
    # The relay must preserve both the argument stream and the final call verbatim.
    call = dict(item, id="rea-item", status="completed")
    args = call["arguments"]
    frames = [
        {"type":"response.output_text.delta","delta":"Inspecting."},
        {"type":"response.output_item.added","output_index":0,
         "item":dict(call, arguments="", status="in_progress")},
        *[{"type":"response.function_call_arguments.delta","item_id":call["id"],"output_index":0,"delta":part}
          for part in (args[:-2],args[-2:])],
        {"type":"response.function_call_arguments.done","item_id":call["id"],"output_index":0,"arguments":args},
        {"type":"response.output_item.done","output_index":0,"item":call},
        {"type":"response.completed","response":{"status":"completed","output":[call]}}]
    backend.stream_body = b"".join(b"data: "+encode(frame)+b"\n\n" for frame in frames) + b"data: [DONE]\n\n"
    previous = len(backend.forwarded)
    connection = http.client.HTTPConnection(ep.hostname,ep.port,timeout=5)
    try:
        connection.request("POST",ep.path+"/responses",encode(dict(payload,stream=True)),
                           {"Content-Type":"application/json","thread-id":thread})
        result = connection.getresponse()
        body = result.read()
        assert result.status == 200 and body == backend.stream_body, (result.status,body)
        assert len(backend.forwarded) == previous+1
    finally:
        connection.close()
        del backend.stream_body


def exercise_session_work(script, root, backend):
    actor, thread = "lead", "user-thread"
    binding = {"id":"c2037002-9238-41de-98ff-7050dd7765bd","number":71}
    state_file = root/"session-work"/(binding["id"]+".json")
    facts = dict(agent_facts(actor,"demo"), agent_role="project_lead", session_id=actor,
                 session_work=binding, sandbox="read-only",relative_directories=["."],
                 ticket_call_policy=ticket_call_policy())
    record = dict(binding,version=1,actor=actor,thread=thread,project="demo",workflow={"private":"DO-NOT-INJECT"})
    def bind(peers=False, owner_role="project_main", **changes):
        owner = {"id":actor,"role":owner_role,
                 "relative_directories":changes.get("relative_directories",facts["relative_directories"])}
        members = [owner] + ([{"id":"other","role":"component","relative_directories":["src"]}] if peers else [])
        save(root/"budget/policy.json", {"version":2,"executionPolicy":{"version":1,"mode":"serial"},
             "projectSessions":{"demo":members},
             "agents":{actor:dict(thread=thread,project="demo",target=0,role=changes.get("agent_role",facts["agent_role"]),
                                  pinnedContext={**facts,**changes})}})
    bind()
    prompt = {"role":"user","content":"Inspect the implementation. Keep this request and its context."}
    previous = [{"role":"user","content":"Earlier request"},{"role":"assistant","content":"Earlier answer"}]
    names = ["ticket_read_file","ticket_build","ticket_create_file","ticket_apply_patch","ticket_stage_text",
             "ticket_checkpoint","run_isolated_command","delegate_tasks","exec_command","collaboration_inbox",
             "read_file","edit_file","create_file"]
    tools = [{"type":"function","name":name} for name in names]
    tools.append({"type":"function","name":"collaboration_request","parameters":{"required":["workflow"],
        "type":"object","properties":{"workflow":{"type":"string"},"peer":{"type":"string"}}}})
    tools.append({"type":"function","name":"ticket_workflow","parameters":{
        "type":"object","properties":{"action":{"type":"string","enum":["compare","apply","propose","task","verify"]}}}})
    payload = {"input":[*previous,prompt],"tools":[*tools,{"type":"local_shell"}],
               "client_metadata":{"x-codex-turn-metadata":json.dumps({"turn_id":"user-turn"})}}
    backend.output = [{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Here is my analysis."}]}]
    with relay_process(script,root,backend) as ep:
        def publish(mode,stage,actions=(),denied=(),request_body=payload,*,verification=False):
            flow = workflow_summary(1,mode,stage,actions,denied,direct=True,verificationOnly=verification)
            state = dict(record,workflowSummary=flow)
            if verification:
                flow["verificationOnly"] = True
                state["workflow"] = {**record["workflow"],"verificationOnly":True}
            save(state_file,state)
            status, response = request(ep,request_body,thread)
            assert status == 200 and response["output"] == backend.output and not response.get("end_turn"), response
            sent = backend.forwarded[-1]
            assert sent.get("tool_choice","auto") == "auto" and sent.get("parallel_tool_calls") is False
            assert sent["input"][1:4] == [*previous,prompt] and "DO-NOT-INJECT" not in str(sent)
            runtime = read_facts(sent["input"][0])
            assert runtime["work_state"] == {"workflow":flow} and "session_work" not in runtime
            assert binding["id"] not in str(sent) and "ticket_call_policy" not in str(sent)
            return {t["name"]:t for t in sent["tools"]}

        writes = ["ticket_create_file","ticket_apply_patch","ticket_stage_text"]
        shell = "run_isolated_command"
        cached = {"type":"additional_tools","tools":tools}
        assert not publish("explore","explore",denied=[*writes,shell,"ticket_build"],
                           request_body=dict(payload,tools=[],input=[*payload["input"],cached]))
        menu = publish("explore","explore",denied=[*writes,shell,"ticket_build"],
                       request_body=dict(payload,input=[*payload["input"],cached]))
        assert set(menu) == {"ticket_read_file"}
        assert backend.forwarded[-1]["input"][-1]["tools"] == []
        answer = backend.output
        # The registered bare name is the only authorized identity.
        read = dict(type="function_call",call_id="read-registered",status="completed",
                    name="ticket_read_file",arguments='{"path":"src/file.txt"}')
        backend.output = [read]
        count = len(backend.forwarded)
        status, response = request(ep,payload,thread)
        assert status == 200 and response["output"] == [read], response
        assert len(backend.forwarded) == count + 1
        backend.output = [dict(read,namespace="foreign")]
        assert request(ep,payload,thread)[0] == 400
        backend.output = answer
        # The direct read-only session may inspect local artifacts. Cached declarations
        # must not bring back shell, write, or arbitrary REA commands.
        inspection = dict(inspection_tool(),defer_loading=True)
        rea_group = [*tools,inspection,{"type":"function","name":"rea_run"}]
        rea_request = dict(payload,tools=rea_group,input=[*payload["input"],dict(cached,tools=rea_group)])
        menu = publish("explore","explore",denied=[*writes,shell,"ticket_build"],request_body=rea_request)
        assert set(menu) == {"ticket_read_file","rea_inspect"}, menu.keys()
        assert menu["rea_inspect"]["parameters"] == inspection["parameters"]
        assert "defer_loading" not in menu["rea_inspect"] and backend.forwarded[-1]["input"][-1]["tools"] == []
        assert backend.counted[-1]["tools"] == backend.forwarded[-1]["tools"]
        backend.output = [{"type":"function_call","name":"rea_inspect",
                           "call_id":"inspect","arguments":json.dumps({"path":"fixture.bin","view":"strings","limit":1})}]
        status, response = request(ep,rea_request,thread)
        assert status == 200 and response["output"] == backend.output, response
        valid, = backend.output
        for args in ({"view":"catalog"},{"view":"inventory","query":"managed"},
                     {"view":"compare_managed_members","path":"old.dll"},
                     {"view":"catalog","path":"old.dll"},
                     {"view":"inspect_analysis_settings"},{"view":"inspect_desktop_application","path":"release"},
                     {"view":"types","path":"demo.dll","offset":1},
                     {"view":"inspect_managed_artifact","path":"demo.dll"},
                     {"view":"compare_artifacts","path":"old.dll","other":"new.dll"},
                     {"view":"compare_managed_members","path":"old.dll","other":"new.dll"},
                     {"view":"compare","path":"old.dll","other":"new.dll"}):
            call = dict(valid, arguments=json.dumps(args))
            inspection_stream(ep,backend,rea_request,thread,call)
            backend.output = [call]
            before = len(backend.forwarded)
            status, response = request(ep,rea_request,thread)
            assert status == 200 and response["output"] == [call] and len(backend.forwarded) == before+1
        for page in ({"query":"Demo.Calculator::Answer"}, {"method":"0x06000001","expected_sha256":"a"*64,"offset":2},
                     {"method":"bad-token","expected_sha256":"a"*64}, {"offset":-1}):
            call = dict(valid,arguments=json.dumps({"path":"Calculator.dll","view":"il",**page}))
            inspection_stream(ep,backend,rea_request,thread,call)
            backend.output = [call]
            before = len(backend.forwarded)
            status, response = request(ep,rea_request,thread)
            assert status == 200 and response["output"] == [call], response
            assert len(backend.forwarded) == before+1
        for limit in (100, 64, 0, -1, 1.5, "20", True, None):
            call = dict(valid,arguments=json.dumps({"path":"fixture.bin","view":"strings","limit":limit}))
            inspection_stream(ep,backend,rea_request,thread,call)
            backend.output = [call]
            before = len(backend.forwarded)
            status, response = request(ep,rea_request,thread)
            assert status == 200 and response["output"] == [call], response
            assert len(backend.forwarded) == before+1
        for invalid in (dict(valid,name="rea_run"), dict(valid,arguments='{"path":"../other/file"}'),
                        dict(valid,arguments='{"path":"file","root":"other"}'),
                        dict(valid,arguments='{"path":"file","view":"unknown"}'),
                        dict(valid,arguments='{"path":"file","view":"inspect_wasm_artifact"}'),
                        dict(valid,arguments='{"path":"file","view":"compare_artifacts","other":"../outside"}'),
                        dict(valid,arguments='{"path":"../escape","view":"compare_managed_members"}'),
                        dict(valid,arguments='{"path":"../escape","limit":100}')):
            backend.output = [invalid]
            assert request(ep,rea_request,thread)[0] == 400
        # Direct work uses its own workflow, not a fabricated dispatch ticket.
        # A registered inspection and five independent file queries preserve
        # their order and identities in both Responses representations.
        from CheckNativeToolRecovery import frames as response_frames, packets, guard_module
        from CoordinatorOutputTests import ticket_declarations
        declarations = ticket_declarations(guard_module)
        batch_request = dict(payload,tools=[declarations[n] for n in (
            "rea_inspect","ticket_find_files","ticket_list_directory",shell)],
            parallel_tool_calls=False,client_metadata={"x-codex-turn-metadata":json.dumps(
                dict(request_kind="turn",thread_id=thread,turn_id="direct-batch"))})
        queries = [dict(read,name="ticket_find_files",call_id=f"find-{i}",
                        arguments=json.dumps(dict(path="src",pattern=glob)))
                   for i,glob in enumerate(("*.h","*.cpp","*.txt"))]
        queries += [dict(read,name="ticket_list_directory",call_id=f"list-{i}",
                         arguments=json.dumps(dict(path=path)))
                    for i,path in enumerate(("src","src/include"))]
        backend.output = [valid,*queries]
        before = len(backend.forwarded)
        status, response = request(ep,batch_request,thread)
        assert status == 200 and response["output"] == backend.output and len(backend.forwarded)==before+1, response
        sent = backend.forwarded[-1]
        assert sent["parallel_tool_calls"] is False and "ticket_call_policy" not in str(sent)
        assert "ticket" not in read_facts(sent["input"][0])["work_state"]
        backend.stream_body = packets(*response_frames(*queries,valid))
        connection = http.client.HTTPConnection(ep.hostname,ep.port,timeout=5)
        try:
            connection.request("POST",ep.path+"/responses",encode(dict(batch_request,stream=True)),
                               {"Content-Type":"application/json","thread-id":thread})
            result = connection.getresponse()
            body = result.read()
            assert result.status == 200 and body == backend.stream_body, (result.status,body)
            assert len(backend.forwarded)==before+2
        finally:
            connection.close()
            del backend.stream_body
        bind(relative_directories=["src"])
        for proposal in ([valid],[*queries,valid]):
            backend.output = proposal
            assert request(ep,batch_request,thread)[0] == 400
        bind(ticket_call_policy={})
        assert request(ep,batch_request,thread)[0] == 400
        bind()
        command = dict(read,name=shell,call_id="direct-command",arguments=json.dumps(dict(command="pwd",cwd=".")))
        backend.output = [command,*queries]
        assert request(ep,batch_request,thread)[0] == 400  # Explore denies commands.
        backend.output = answer
        assert shell in publish("standard","work",request_body=batch_request)
        backend.output = [command,*queries]
        assert request(ep,batch_request,thread)[0] == 400  # No execution evidence yet.
        manifest = ReceiptManifest(root,"demo",actor,binding["number"],1,"direct-bound")
        save(manifest.path.parent/"identity.json",dict(version=1,actorId=actor,projectId="demo",
             number=binding["number"],workspaceId="direct-bound",writableDirectories=["."],projectRoot=str(root/"direct-project")))
        status, response = request(ep,batch_request,thread)
        assert status == 200 and response["output"] == backend.output, response
        backend.output = [queries[0],dict(command,call_id="new-id")]
        replay = dict(batch_request,input=[*payload["input"],command,
            dict(type="function_call_output",call_id=command["call_id"],output="completed")])
        assert request(ep,replay,thread)[0] == 400
        backend.output = answer
        denied = [*writes,shell,"ticket_build","rea_inspect"]
        assert set(publish("explore","explore",denied=denied,request_body=rea_request)) == {"ticket_read_file"}
        for forbidden in ("ticket_build", "ticket_apply_patch", "exec_command", "collaboration_request", "delegate_tasks"):
            backend.output = [{"type":"function_call","name":forbidden,
                               "call_id":"forged","arguments":"{}"}]
            assert request(ep,payload,thread)[0] == 400
        # Direct development has no document publisher. A valid first read must
        # not escape before a later write is rejected, even on the SSE path.
        ns = "unregistered"
        read = dict(type="function_call",name="ticket_read_file",call_id="earlier-read",
                    arguments='{"path":"src/demo.txt"}')
        for namespace, name in (("","create_file"), ("",ns+"::create_file"),
                                ("",ns+"__create_file"), ("","ticket_create_file"), ("","unlisted_tool")):
            denied = dict(type="function_call",name=name,call_id="forged-write",arguments='{"content":"private-marker"}')
            if namespace:
                denied["namespace"] = namespace
            backend.output = [read,denied]
            frames = [{"type":"response.output_item.done","item":item} for item in backend.output]
            frames.append({"type":"response.completed","response":{"status":"completed","output":backend.output}})
            backend.stream_body = b"".join(b"data: "+encode(f)+b"\n\n" for f in frames) + b"data: [DONE]\n\n"
            try:
                for stream in (False,True):
                    before = len(backend.forwarded)
                    status, response = request(ep,dict(payload,stream=stream),thread)
                    assert status == 400 and len(backend.forwarded) == before+1, response
                    message = response["error"]["message"]
                    assert response["error"]["code"] == "tool_unavailable", response
                    assert message == "当前任务未开放此操作，未执行工具调用。", message
                    assert not any(marker in str(response) for marker in ("earlier-read","forged-write","private-marker"))
            finally:
                del backend.stream_body
        # With complete native turn and response identities the same forbidden
        # mixed proposal stays private, but the kernel may request text once.
        native = dict(payload,stream=True,client_metadata={"x-codex-turn-metadata":json.dumps(
            dict(request_kind="turn",thread_id=thread,turn_id="current-explore"))})
        headers = {"Content-Type":"application/json","thread-id":thread}
        header = guard_module.tool_rejection.HEADER
        count = len(backend.forwarded)
        write = dict(read,name="create_file",call_id="private-write",arguments='{"content":"private-marker"}')
        for attempt,items in enumerate(([read,write],answer)):
            backend.stream_body = packets(*response_frames(*items))
            connection = http.client.HTTPConnection(ep.hostname,ep.port,timeout=5)
            try:
                connection.request("POST",ep.path+"/responses",encode(native),headers)
                result = connection.getresponse()
                body = result.read()
                assert len(backend.forwarded)==count+attempt+1,(attempt,result.status,body[:400])
                assert {t["name"] for t in backend.forwarded[-1]["tools"]} == {"ticket_read_file"}
                if not attempt:
                    assert result.status==422 and json.loads(body)["error"]["code"]=="tool_rejected",body
                    assert result.getheader(header)
                    headers[header] = result.getheader(header)
                else:
                    assert result.status==200 and not result.getheader(header) and body==backend.stream_body,body
                assert all(value not in body for value in (b"private-marker",b"earlier-read",b"private-write"))
            finally:
                connection.close()
                del backend.stream_body
        backend.output = answer
        following = dict(payload,input=[*payload["input"],
            {"type":"function_call","call_id":"r","name":"ticket_read_file","arguments":"{}"},
            {"type":"function_call_output","call_id":"r","output":"original response"}])
        menu = publish("debug","compare",["compare"],[*writes,shell],following)
        assert set(menu) == {"ticket_read_file","ticket_build","ticket_workflow"}
        assert menu["ticket_workflow"]["parameters"]["properties"]["action"]["enum"] == ["compare"]
        assert backend.forwarded[-1]["input"][-2:] == following["input"][-2:]
        compact = dict(following, instructions="Summarize this conversation.", tool_choice="required",
                       client_metadata={"x-codex-turn-metadata":json.dumps({"request_kind":"compaction"})})
        assert request(ep,compact,thread)[0] == 200
        summary = backend.forwarded[-1]
        assert not summary["tools"] and "tool_choice" not in summary
        assert summary["input"][1:] == following["input"] and summary["instructions"] == compact["instructions"]
        assert set(publish("debug","fix",denied=[shell])) == {*writes,"ticket_read_file","ticket_build"}
        assert set(publish("change","build")) == {*writes,"ticket_read_file","ticket_build",shell}
        bind(verificationOnly=True)
        menu = publish("standard","work",verification=True)
        assert set(menu) == {"ticket_read_file","ticket_build"}, menu
        params = menu["ticket_build"]["parameters"]
        assert {"system","mode","cwd"} <= set(params["required"])
        assert set(params["properties"]["system"]["enum"]) == {"go","cmake"}
        assert params["properties"]["mode"]["enum"] == ["test"]
        assert set(publish("standard","ready",verification=True)) == {"ticket_read_file","ticket_build"}
        for role, bound in (("test", True), ("test", False), ("read", True), ("unrecognized", True)):
            child = dict(agent_facts("temp","demo"),agent_role=role,session_id=actor,task_id="temp-work",
                         verificationOnly=True,sandbox="read-only")
            parent = dict(agent_facts(actor,"demo"),agent_role="project_lead",session_id=actor,task_id="parent")
            row = dict(thread="child-thread",project="demo",role=role,target=0,pinnedContext=child)
            if bound:
                row.update(parentAgent=actor,billingTask="parent")
            save(root/"budget/policy.json", dict(version=2,executionPolicy=dict(version=1,mode="serial"),
                 projectSessions={"demo":[dict(id=actor,role="project_main",relative_directories=["."])]},
                 agents={actor:dict(thread=thread,project="demo",role="project_lead",target=0,pinnedContext=parent),
                         "temp":row}))
            permitted = role == "test" and bound
            if permitted:
                backend.output = [dict(type="function_call",name="ticket_build",
                    call_id="child-test",arguments=json.dumps(dict(system="go",mode="test",cwd=".")))]
            status, response = request(ep,payload,"child-thread")
            assert status == 200 and response["output"] == backend.output, (role,bound,response)
            sent = backend.forwarded[-1]
            offered = {tool["name"]:tool for ns in sent["tools"] for tool in ns.get("tools",[ns])}
            assert ("ticket_build" in offered) == permitted and set(offered) <= {"read_file","ticket_build"}, (role,bound,offered)
            if role in ("test","read"):
                assert "read_file" in offered, (role,bound,offered)
            if permitted:
                assert offered["ticket_build"]["parameters"]["properties"]["mode"]["enum"] == ["test"]
                assert sent["parallel_tool_calls"] is False
                backend.output = answer
        for prefix in (".", "docs/final"):
            bind(output_directory="D:/configured/export",ticket_output_directory=prefix)
            publish("change","build")
            sent = backend.forwarded[-1]
            runtime = read_facts(sent["input"][0])
            rules = sent["instructions"]
            assert runtime["ticket_output_directory"] == prefix and runtime["output_directory"] == "D:/configured/export"
            assert "ticket_output_directory" in rules and "only the filename" in rules
            assert all(s not in rules for s in ("D:/configured/export","docs/final","@output/","path_base=project"))
            publish("explore","explore",denied=[*writes,shell,"ticket_build"])
            rules = backend.forwarded[-1]["instructions"]
            assert "ticket_output_directory" not in rules and "@output/" not in rules and "Read-only" in rules
        bind()
        assert set(publish("spec","apply",["apply"],[*writes,shell,"ticket_build"])) == {"ticket_workflow","ticket_read_file"}
        mismatch = dict(payload,tools=[*tools[:-1],dict(tools[-1],parameters={"properties":{"action":{"enum":["compare"]}}})])
        before = len(backend.forwarded)
        assert request(ep,mismatch,thread)[0] == 400 and len(backend.forwarded)==before
        assert shell in publish("spec","implement",["task"])
        assert shell not in publish("spec","verify",["verify"],[shell])
        bind(True,owner_role="component",agent_role="component_lead")
        assert "ticket_build" in publish("change","build")
        bind()
        save(state_file,dict(record,workflowSummary=workflow_summary(1,"debug","escalated",["resume"],direct=True)))
        before = len(backend.forwarded)
        terminal = host_lookup(ep,payload,thread,False,terminal=True)
        assert host_lookup(ep,payload,thread,True,terminal=True) == terminal and len(backend.forwarded) == before
        valid = dict(record,workflowSummary=workflow_summary(1,"change","build",direct=True))
        def rejected(body=payload):
            status, response = request(ep,body,thread)
            assert status == 400 and len(backend.forwarded) == before, response
        for invalid in (dict(id="other"),dict(number=72),dict(version=True),dict(project="another"),
                        dict(actor="another"),dict(thread="old-thread"),dict(workflowSummary={}),
                        dict(completed=True,workflowSummary=dict(valid["workflowSummary"],completed=True))):
            save(state_file,{**valid,**invalid})
            rejected()
        save(state_file,valid)
        rejected(dict(payload,tool_choice={"type":"function","name":"exec_command"}))
        for invalid in (dict(peers=True),dict(owner_role="component"),dict(agent_role="test"),dict(isolated_work_order=True),
                        dict(session_id="another"),dict(session_work=dict(binding,id="../other")),
                        dict(session_work=dict(binding,number=True))):
            bind(**invalid)
            rejected()
        # The same thread must lose the direct menu on the next ordinary or coordinated request.
        bind(session_work=None)
        rejected()
        facts.pop("session_work")
        bind()
        backend.output = []
        assert request(ep,dict(payload,input=[cached,*payload["input"]]),thread)[0] == 200
        assert "ticket_" not in str(backend.forwarded[-1]["tools"])
        assert "workflow" not in str(backend.forwarded[-1]["input"][1])
        bind(True)
        assert request(ep,dict(payload,tools=rea_group),thread)[0] == 200
        coordinated = backend.forwarded[-1]
        assert coordinated["tool_choice"] == "required"
        assert "rea_inspect" not in str(coordinated["tools"]) and "rea_run" not in str(coordinated["tools"])
        assert "workflow" not in str(coordinated["tools"]) and "Choose workflow" not in str(coordinated["input"])
    print("PASS: direct session workflow, scoped menus, preserved conversation, host pause and stale identities")


def exercise(script, root, backend):
    private = root/"workspaces"/digest(b"demo")/"tickets/1"
    workspace = root/"demo-project"
    actor, thread = "implementation", "component-thread"
    facts = dict(agent_facts(actor,"demo"), agent_role="component_lead", session_id=actor, relative_directories=["src"], sandbox="read-only",
                 isolated_work_order=True, isolated_executor=True, ticket_call_policy=ticket_call_policy(),
                 output_directory="F:/external/exports")
    members = [{"id":"lead","name":"Lead","role":"project_main","relative_directories":["."]},
               {"id":actor,"name":"core","role":"component","relative_directories":["src"]},
               {"id":"tests","name":"Quality","role":"component","relative_directories":["spec","fixtures"]}]
    save(root/"budget/policy.json",{"agents":{actor:{"project":"demo","role":"component_lead","target":0,"thread":thread,"pinnedContext":facts}},
                                    "version":2,"executionPolicy":{"version":1,"mode":"serial"},
                                    "projectSessions":{"demo":members}})
    boundary = {"kind":"execute","event_id":"evt","project":"demo","number":1,"revision":2,"requester":"lead","responder":actor}
    job = {"kind":"execute","eventId":"evt","owner":actor,"turn":"resume","number":1,
           "revision":2,"phase":"running","resumedFrom":"old"}
    origin = {"userRequest":"Fix the score and test it", "turn":"human-turn", "thread":"lead-thread"}
    sibling = dict(number=2,project="demo",requester="lead",responder="tests",title="Independent score tests",origin=origin,
                   acceptance="PRIVATE-SIBLING-CRITERIA",events=[{"action":"create"},{"action":"accept","note":"PRIVATE-SIBLING-NOTE"}])
    save(root/"collaborations/2.json", sibling)
    save(root/"collaborations/3.json",dict(sibling,number=3,title="UNRELATED",origin=dict(origin,turn="another-turn")))
    save(root/"collaborations/4.json",dict(sibling,number=4,title="OTHER-PROJECT",project="unrelated"))
    save(root/"collaboration-dispatch.json",{"version":1,"turns":[],"jobs":[job,dict(job,owner="tests",number=2,phase="queued")]})
    save(root/"collaborations/1.json",dict(boundary,title="Fix score",acceptance="expect 9",
         events=[{"action":"create"},{"action":"accept"}],origin=origin))
    save(private/"identity.json",{"projectId":"demo","number":1,"actorId":actor,"workspaceId":"snapshot","projectRoot":str(workspace)})
    publish_origin(root,"demo","lead",origin,[1,2])
    receipts = ReceiptManifest(root,"demo",actor,1,2,"snapshot")

    receipt_turn = job["resumedFrom"]
    def receipt(key, name, tm, output, status="completed", **overrides):
        call = {"session":actor,"thread":thread,"turn":receipt_turn,"ticketNumber":1,"ticketRevision":2,
                "id":key,"name":name,"args":{"path":"src/score.cpp"},"status":status,
                "startedMs":tm,"cwd":str(workspace),"workspaceId":"snapshot","ticketDirectory":str(private),
                "output":json.dumps(output),**overrides}
        filename = digest("\0".join(call[k] for k in ("thread","turn","id")).encode()) + ".json"
        path = root/"project-tool-runs"/digest(actor.encode())/filename
        save(path,call)
        if (call["ticketNumber"],call["ticketRevision"],call["session"],call["workspaceId"]) == (1,2,actor,"snapshot"):
            receipts.add(path)
    receipt("r","ticket_read_file",1,{"ok":True,"version":"A","lines":["old"]})
    score = fixture_path(workspace/"src/score.cpp")
    score.parent.mkdir(parents=True, exist_ok=True)
    score.write_bytes(b"int score = 9;\n")
    edited_version = digest(score.read_bytes())
    receipt("x","ticket_apply_patch",2,{"ok":True,"status":"modified","version":edited_version})
    def candidate_version():
        base=fixture_path(workspace)
        files=sorted((path.relative_to(base).as_posix(),digest(path.read_bytes()))
                     for path in base.rglob("*") if path.is_file())
        return digest(json.dumps(files,separators=(",",":"),ensure_ascii=False).encode())
    def publish_build(key,target,turn=None):
        return publish_build_inputs(private,workspace,"snapshot",2,actor,thread,turn or receipt_turn,key,target)
    default_build = dict(system="go",cwd="src")
    pending_candidate = publish_build("b",default_build)
    receipt("b","ticket_build",3,{"ok":True,"kind":"build","system":"go","cwd":"src","exit_code":0,
            "candidate_version":pending_candidate,"original_call_id":"b","reused":False,"evidence_kind":"executed"},
            args=default_build,processCandidate=pending_candidate)
    pending_target = dict(system="go",mode="plugin",cwd="src")
    receipt("pending","ticket_build",4,{},status="running",args=pending_target,processCandidate=pending_candidate)
    for key in ("lookup1","lookup2"):
        receipt(key,"ticket_search_text",5,{"ok":True,"matches":[]},args={"path":"spec","query":"score"})
    receipt("new-result","ticket_search_text",5,{"ok":True,"matches":["changed"]},args={"path":"spec","query":"score"})
    receipt("near","ticket_list_directory",5,{"ok":True,"entries":[]},args={"path":"spec-tools"})
    for i, bad in enumerate(({"session":"other"},{"ticketNumber":2},{"ticketRevision":1},
                             {"thread":"other-thread"},{"workspaceId":"replaced"},{"cwd":str(root/"real-project")})):
        receipt(f"foreign-{i}","ticket_apply_patch",5,{"ok":True,"version":"LEAK","status":"modified"},**bad)
    hist = [{"type":"function_call_output","name":"gamesprout_collaboration_event","output":json.dumps(boundary)}]
    for key, name in (("in","collaboration_inbox"),("r","ticket_read_file"),("x","ticket_apply_patch"),("b","ticket_build")):
        hist += [{"type":"function_call","name":name,"call_id":key,"arguments":'{"number":1}' if key=="in" else "{}"},
                 {"type":"function_call_output","call_id":key,"output":"obsolete source" if key=="r" else "ok"}]
    rule = {"role":"developer","content":"Keep the original developer rule"}
    old = [{"role":"user","content":"OLD-ORDER-SENTINEL"},rule,
           {"type":"function_call","call_id":"old-tool","name":"ticket_read_file","arguments":"{}"},
           {"type":"function_call_output","call_id":"old-tool","output":"OLD-ORDER-SENTINEL"}]
    req = {"input":[*old,*hist],"tools":[{"type":"function","name":"collaboration_inbox"}],
           "client_metadata":{"x-codex-turn-metadata":json.dumps({"turn_id":"resume"})}}
    def sent(ep, expected_output=None):
        code, response = request(ep,req,thread)
        assert code == 200, (response,[t["name"] for t in backend.forwarded[-1].get("tools",[])],
                             backend.forwarded[-1].get("tool_choice"),backend.forwarded[-1].get("instructions","")[-1300:])
        if expected_output is not None:
            assert response["output"] == expected_output and not response.get("end_turn"), response
        inputs = backend.forwarded[-1]["input"]
        frame = next((item for item in inputs if item.get("role") == "user"
                      and isinstance(item.get("content"),list)
                      and item["content"][0].get("text","").startswith("<agent_runtime_context>")), None)
        return (read_facts(frame).get("work_state") if frame else None), inputs
    checkpoint_tool = {"type":"function","name":"ticket_checkpoint","parameters":{
        "type":"object","additionalProperties":False,"required":["next","reason"],"properties":{
            "next":{"type":"string","enum":["inspect","change","verify","report"]},
            "reason":{"type":"string","minLength":1,"maxLength":500},"public_note":{"type":"string","maxLength":240}}}}
    with relay_process(script,root,backend) as ep:
        opening = {**req,"input":[hist[0]],"tools":[{"type":"function","name":"collaboration_inbox"},checkpoint_tool,
                                inspection_tool()]}
        before = len(backend.forwarded)
        initial = host_lookup(ep,opening,thread,False)
        assert host_lookup(ep,opening,thread,True) == initial
        assert not initial.get("namespace") and initial["name"] == "collaboration_inbox"
        assert json.loads(initial["arguments"]) == {"number":1} and len(backend.forwarded)==before
        prior_boundary = {**boundary,"event_id":"prior-native-event"}
        resumed_boundary = {**boundary,"reconcile":True,"resumed_from":"old"}
        replay = {**opening,"input":[{**hist[0],"output":json.dumps(prior_boundary)},
            {**initial,"call_id":"old-inbox"},{"type":"function_call_output","call_id":"old-inbox","output":"earlier receipt"},
            {**hist[0],"output":json.dumps(resumed_boundary)}]}
        assert host_lookup(ep,replay,thread,True) == initial and len(backend.forwarded)==before
        continuation = {**opening,"input":[hist[0],initial,{"type":"function_call_output","call_id":initial["call_id"],
                                                            "output":"reply from the registered native tool"}]}
        assert request(ep,continuation,thread)[0]==200 and len(backend.forwarded)==before+1
        assert "reply from the registered native tool" in str(backend.forwarded[-1]["input"])
        state, inputs = sent(ep)
        assert "ticket_call_policy" not in str(backend.forwarded[-1])
        assert state["ticket"]["acceptance"]=="expect 9" and state["resumed_from"]=="old"
        assert state["background"]=={"original_user_request":origin["userRequest"]}
        assert "original_request" not in state["ticket"]
        assert state["sibling_assignments"]==[{"number":2,"title":"Independent score tests","owner":"tests",
            "owner_name":"Quality","directories":["spec","fixtures"],"status":"accepted","phase":"queued"}]
        assert all(marker not in str(inputs) for marker in ("PRIVATE-SIBLING","UNRELATED","OTHER-PROJECT"))
        # Isolation is authoritative even for valid-looking files. An unrelated
        # damaged record appearing while the relay is live must not block #1.
        quarantine = root/"collaboration-quarantine.json"
        origin_path = publish_origin(root,"demo","lead",origin,[1,2])
        page = json.loads(fixture_path(origin_path).read_bytes())
        save(origin_path,dict(page,preparing=3))
        before = len(backend.forwarded)
        assert request(ep,req,thread)[0]>=400 and len(backend.forwarded)==before
        save(origin_path,page)
        save(quarantine,dict(version=1,files=["5.json"],numbers=[6]))
        save(root/"collaborations/5.json",dict(sibling,number=5,title="EXCLUDED-FILE"))
        save(root/"collaborations/6.json",dict(sibling,number=6,title="EXCLUDED-NUMBER"))
        fixture_path(root/"collaborations/7.json").write_bytes(b"{")
        save(root/"collaborations/8.json",dict(sibling,number=8,events=[{"action":[]}]))
        save(root/"collaborations/9.json",[])
        publish_origin(root,"demo","lead",origin,[1,2,5,6])
        isolated, _ = sent(ep)
        assert isolated["sibling_assignments"] == state["sibling_assignments"], isolated
        save(quarantine,dict(version=1,files=[],numbers=[1]))
        before = len(backend.forwarded)
        assert request(ep,req,thread)[0] >= 400 and len(backend.forwarded)==before
        for n in range(5,10):
            fixture_path(root/f"collaborations/{n}.json").unlink()
        publish_origin(root,"demo","lead",origin,[1,2])
        save(quarantine,dict(version=1,files=[],numbers=[]))
        observed = state["activity"]
        assert observed["scope_counts"]=={"assigned":1,"sibling":3,"other":1}
        assert observed["same_query_and_result_repeats"]==1 and observed["completed_edits"]==1
        assert state["edits"]==[{"call_id":"x","tool":"ticket_apply_patch","path":"src/score.cpp","status":"completed",
                                 "version":edited_version,"change":"modified","current":True}], state
        score.unlink()
        missing = sent(ep)[0]["edits"][0]
        assert missing["current"] is False and missing["current_unknown"] is True, missing
        score.write_bytes(b"int score = 8;\n")
        replaced = sent(ep)[0]["edits"][0]
        assert replaced["current"] is False and not replaced.get("current_unknown"), replaced
        score.write_bytes(b"int score = 9;\n")
        assert sent(ep)[0]["edits"][0]["current"] is True
        assert state["last_build"]["exit_code"]==0 and state["last_build"]["current"] and state["last_build"]["mode"]=="default"
        assert state["pending"][0]["call_id"]=="pending"
        assert "LEAK" not in str(inputs) and "obsolete source" not in str(state)
        assert inputs[-len(hist):] == hist, "Current native history was rewritten"
        assert inputs[0] == rule and "OLD-ORDER-SENTINEL" not in str(inputs)
        assert inputs[-4:] == hist[-4:]
        # Native compaction appends the summary request as a user message, even
        # when the current ticket already carries a full tool/result pair.
        compact_meta = {"x-codex-turn-metadata":json.dumps({"turn_id":"resume","request_kind":"compaction"})}
        def switch(text):
            return {"role":"developer","content":text,"internal_chat_message_metadata_passthrough":{
                "content_item_kinds":["model_switch.instructions"]}}
        event = {**hist[0],"internal_chat_message_metadata_passthrough":{"turn_id":"resume","thread_id":thread}}
        prior = {**hist[0],"output":json.dumps({**boundary,"number":2,"event_id":"previous-ticket"})}
        summary = {"role":"user","content":"SUMMARY-REQUEST"}
        analysis = {"role":"assistant","content":"CURRENT-ANALYSIS"}
        proof = [{"type":"function_call","name":"ticket_read_file","call_id":"proof","arguments":"{}"},
                 {"type":"function_call_output","call_id":"proof","output":"CURRENT-RECEIPT"}]
        opaque = {"type":"compaction","encrypted_content":"opaque-previous"}
        old_summary = {"role":"user","content":"OLD-ORDER-SENTINEL",
                       "internal_chat_message_metadata_passthrough":{"turn_id":"old"}}
        current_summary = {"role":"user","content":"current summary",
                           "internal_chat_message_metadata_passthrough":{"turn_id":"resume"}}
        for anchor in ([event], [opaque], [event,opaque], [old_summary,current_summary]):
            for pair in ([], proof):
                history = [prior,*old,switch("previous-model"),*anchor,switch("superseded-model"),
                           analysis,*pair,switch("latest-model"),summary]
                compact = {**req,"input":history,"client_metadata":compact_meta,
                           "tools":[*req["tools"],{"type":"function","name":"edit_file"},{"type":"function","name":"create_file"}]}
                for repeat in range(2):
                    code, reply = request(ep,compact,thread)
                    assert code == 200, reply
                    sent_request = backend.forwarded[-1]
                    visible = sent_request["input"]
                    assert not sent_request["tools"] and "tool_choice" not in sent_request
                    assert "output_directory" in sent_request["instructions"] and "@output/" not in sent_request["instructions"]
                    assert any("F:/external/exports" in str(item) for item in visible)
                    assert all(item in visible for item in (analysis, *pair, summary, switch("latest-model")))
                    if current_summary in anchor:
                        assert current_summary in visible
                    assert not any(marker in str(visible) for marker in (
                        "previous-ticket","OLD-ORDER-SENTINEL","previous-model","superseded-model","opaque-previous"))
        # X16: no pending mail. Only the current pair follows the typed native summary.
        def owned(item,owner):
            return dict(item,internal_chat_message_metadata_passthrough=dict(thread_id=thread,turn_id=owner))
        local = owned(current_summary,"resume")
        local["internal_chat_message_metadata_passthrough"]["content_item_kinds"]=["compaction.summary"]
        restored = [owned(item,"resume") for item in proof]
        regular = {**req,"input":[prior,*old,local,*restored],
                   "client_metadata":{"x-codex-turn-metadata":json.dumps(dict(turn_id="resume",thread_id=thread,request_kind="turn"))}}
        previous_output = backend.output
        backend.output = [dict(type="message",role="assistant",content=[dict(type="output_text",text="Received.")])]
        code,reply = request(ep,regular,thread)
        backend.output = previous_output
        assert code==200,reply
        visible = backend.forwarded[-1]["input"]
        assert sum(x.get("call_id")=="proof" and x.get("type")=="function_call" for x in visible)==1
        assert sum(x.get("call_id")=="proof" and x.get("output")=="CURRENT-RECEIPT" for x in visible)==1
        assert "OLD-ORDER-SENTINEL" not in str(visible) and "previous-ticket" not in str(visible)
        before = len(backend.forwarded)
        for mismatch in ([owned(proof[0],"old"),restored[1]],[restored[0],owned(proof[1],"old")]):
            code,_ = request(ep,{**regular,"input":[prior,*old,local,*mismatch]},thread)
            assert code==400 and len(backend.forwarded)==before
        for invalid in (prior, {**event,"internal_chat_message_metadata_passthrough":{"turn_id":"another"}},
                        {**event,"internal_chat_message_metadata_passthrough":{"thread_id":"other"}}):
            before = len(backend.forwarded)
            code, _ = request(ep,{**compact,"input":[invalid,analysis,*proof,summary]},thread)
            assert code == 400 and len(backend.forwarded) == before
        original = req["input"]
        req["input"]=[{**hist[0],"output":json.dumps({**boundary,"event_id":"from-another-work-order"})},*hist[1:]]
        forwarded = len(backend.forwarded)
        assert request(ep,req,thread)[0] == 400 and len(backend.forwarded) == forwarded
        req["input"]=original
        receipt("pending","ticket_build",4,{},status="cancelled",args=pending_target,processCandidate=pending_candidate)
    # A fresh relay must reconstruct the known outcome and preserve the interrupted call.
    with relay_process(script,root,backend) as ep:
        state, _ = sent(ep)
        assert state["last_build"]["current"] and state["pending"][0]["status"]=="cancelled"
        identity_path = private/"identity.json"
        live = fixture_path(identity_path).read_bytes()
        for bad, body in ((private/"imports.json",{"files":{"api.hpp":"new"}}),
                          (identity_path,dict(json.loads(live),group="obsolete"))):
            save(bad,body)
            original = fixture_path(bad).read_bytes()
            before = len(backend.forwarded)
            code, reason = request(ep,req,thread)
            assert code>=400 and len(backend.forwarded)==before and fixture_path(bad).read_bytes()==original,(code,reason)
            if bad==identity_path:
                fixture_path(bad).write_bytes(live)
            else:
                fixture_path(bad).unlink()
        assert sent(ep)[0]["last_build"]["current"]
        receipt("y","ticket_apply_patch",6,{"ok":True,"status":"modified","version":"C"})
        assert sent(ep)[0]["edits"][0]["version"]=="C"
        original_tools = req["tools"]
        build_menu = {"type":"function","name":"ticket_build","parameters":{
            "type":"object","required":["system","cwd"],"additionalProperties":False,"properties":{
                "cwd":{"type":"string"},"system":{"type":"string","enum":["go","cmake"]},
                "mode":{"type":"string","enum":["default","plugin","test"]},"fresh":{"type":"boolean"}}}}
        req["tools"]=[*original_tools,checkpoint_tool,build_menu]
        def retry_build(key, candidate=None, target=pending_target):
            receipt(key,"ticket_build",7 if key=="b2" else 6,dict(target,ok=True,kind="build",exit_code=0,
                    candidate_version=candidate or pending_candidate,reused=False,original_call_id=key,
                    evidence_kind="executed",artifact_path="/tmp/b/plugin.so"),args=target,
                    turn="resume" if key=="b2" else "earlier-"+key,
                    **({"processCandidate":candidate} if candidate else {}))
        for key,candidate,target in (("missing-candidate",None,pending_target),
                                     ("different-candidate",digest(b"other"),pending_target),
                                     ("different-target",pending_candidate,dict(pending_target,cwd="other"))):
            retry_build(key,candidate,target)
            retry_state=sent(ep)[0]
            assert retry_state["pending_count"]==1 and retry_state["blocking_pending_count"]==0,retry_state
            assert retry_state["pending"][0]["candidate_version"]==pending_candidate
        proposal = dict(type="function_call",name="ticket_build",call_id="b2",arguments=json.dumps(pending_target))
        backend.output = [proposal]
        before_retry = len(backend.forwarded)
        sent(ep,[proposal])
        assert len(backend.forwarded)==before_retry+1
        backend.output = []
        assert publish_build("b2",pending_target,"resume")==pending_candidate
        retry_build("b2",pending_candidate)
        backend.output = [dict(type="function_call",name="ticket_checkpoint",call_id="after-b2",
                               arguments=json.dumps(dict(next="report",reason="Confirm changed candidate.")))]
        rebuilt = sent(ep,backend.output)[0]
        assert rebuilt["activity"]["lookup_control"]["trigger"] == "handoff"
        backend.output = []
        req["tools"]=original_tools
        assert not rebuilt["pending"] and rebuilt["last_build"]["current"]
        assert (rebuilt["last_build"]["cwd"], rebuilt["last_build"]["mode"], rebuilt["last_build"]["artifact_path"]) == (
            "src", "plugin", "/tmp/b/plugin.so")
        receipt("duplicate","ticket_create_file",8,{"ok":False,"code":"ALREADY_EXISTS"},
                status="failed",args={"path":"src/score.cpp","content":"wrong"})
        assert sent(ep)[0]["last_build"]["current"]
        receipt("created","ticket_create_file",9,{"ok":True,"status":"added","version":"new"},
                args={"path":"src/new.cpp","content":"hello"})
        created_state = sent(ep)[0]
        assert not created_state["last_build"]["current"]
        assert created_state["edits"][-1]["path"]=="src/new.cpp" and created_state["edits"][-1]["change"]=="added"
        assert created_state["activity"]["completed_edits"]==3
        receipt("shell","run_isolated_command",10,{"stdout":"it passed"})
        state = sent(ep)[0]
        assert not state["last_build"]["current"] and not state["edits"][0]["current"]
        # These requests and checkpoint decisions are made by the running worker after recovery.
        receipt_turn = job["turn"]
        # Directory queries that return the same records still trigger the no-progress checkpoint.
        # RecoveredReadTests exercises the separate, range-specific rules for source reads.
        previous_tools = req["tools"]
        specs = [{"type":"function","name":name} for name in ("ticket_read_file","ticket_read_draft","ticket_list_directory","ticket_apply_patch","ticket_get_changes","collaboration_request")]
        specs.append(inspection_tool())
        specs.append(checkpoint_tool)
        req["tools"] = specs
        def page(i, lo, hi, version="version1", path="src/ledger"):
            receipt(str(i), "ticket_read_file", i, {"ok":True,"version":version,
                "lines":[{"number":n, "text":f"row {n}"} for n in range(lo,hi+1)]},
                args={"path":path,"start_line":lo,"line_count":hi-lo+1})
        def directory(i, path, offset, entry="inventory.txt"):
            receipt(str(i), "ticket_list_directory", i, {"ok": True, "entries": [entry]},
                    args={"path": path, "offset": offset})
        def respond(name=None, args=None):
            backend.output = [{"type":"function_call","name":name,
                               "call_id":"reply","arguments":json.dumps(args or {})}] if name else []
        ledger, rules = "src/ledger", "src/score_rules"
        for i in range(11,23):
            directory(i, ledger if i < 17 else rules, i)
        state,_ = sent(ep)
        assert "lookup_control" not in state["activity"]
        # Discovering the REA menu is not reading the project's root directory.
        for i,view in enumerate(("inventory", "catalog", "catalog", "catalog", "catalog")):
            receipt(f"menu-{i}", "rea_inspect", 22, {"ok":True, "view":view, "items":["index"]}, args={"view":view})
        assert sent(ep)[0]["activity"] == state["activity"]
        assert (state["ticket"]["kind"],state["ticket"]["phase"]) == ("execute","running")
        ordinary = backend.forwarded[-1]
        names = {f["name"] for f in ordinary["tools"]}
        assert names == {f["name"] for f in specs}, names
        assert backend.counted[-1]["tools"] == ordinary["tools"]
        assert ordinary.get("tool_choice","auto") == "auto"
        # Same assignment, successive real relay requests. The host controls the
        # active workflow; neither prior declarations nor user text can grant a tool.
        order_path = root/"collaborations/1.json"
        original_order = json.loads(fixture_path(order_path).read_bytes())
        enabled = [{"type":"function","name":name} for name in ("run_isolated_command","ticket_build","ticket_create_file")]
        enabled.append({"type":"function","name":"ticket_workflow","parameters":{"type":"object",
            "properties":{"action":{"type":"string","enum":["propose","apply","compare","hypothesize"]}}}})
        original_tools = req["tools"]
        req["tools"] = [*specs,*enabled]
        def publish(flow):
            flow = workflow_summary(2,**flow)
            save(order_path, {**original_order,"workflow":{"private":"DO-NOT-INJECT"},"workflowSummary":flow})
            projected, current = sent(ep)
            assert projected["workflow"] == flow and "DO-NOT-INJECT" not in str(current)
            return {tool["name"]:tool for tool in backend.forwarded[-1]["tools"]}
        writes = ["ticket_apply_patch","ticket_create_file","run_isolated_command"]
        menu = publish(dict(mode="explore",stage="explore",actions=[],denied_tools=writes+["ticket_build"]))
        assert set(menu).isdisjoint(writes+["ticket_build","ticket_workflow"]) and "ticket_read_file" in menu
        assert "rea_inspect" in menu
        assert menu["ticket_checkpoint"]["parameters"]["properties"]["next"]["enum"] == ["inspect","report"]
        assert "il" in menu["rea_inspect"]["parameters"]["properties"]["view"]["enum"]
        respond("rea_inspect", {"path":"src/Calculator.dll","view":"il","method":"0x06000003","expected_sha256":"a"*64,"offset":64})
        before = len(backend.forwarded)
        sent(ep,backend.output)
        assert len(backend.forwarded) == before+1
        inspection_stream(ep,backend,req,thread,backend.output[0])
        # The authorized host must be able to return a parameter failure
        # without an extra generation or a transport failure.
        for options in ({"limit":100},{"limit":"20"},{"view":"compare"},{"view":"inventory"}):
            respond("rea_inspect", {"path":"src/fixture.bin",**options})
            before = len(backend.forwarded)
            sent(ep,backend.output)
            assert len(backend.forwarded) == before+1
            inspection_stream(ep,backend,req,thread,backend.output[0])
        respond()
        menu = publish(dict(mode="debug",stage="compare",actions=["compare"],denied_tools=writes))
        assert set(menu).isdisjoint(writes) and "ticket_build" in menu
        assert menu["ticket_workflow"]["parameters"]["properties"]["action"]["enum"] == ["compare"]
        menu = publish(dict(mode="debug",stage="fix",actions=[],denied_tools=["run_isolated_command"]))
        assert "ticket_apply_patch" in menu and "ticket_workflow" not in menu
        output_rules = backend.forwarded[-1]["instructions"]
        assert "sandbox" in output_rules and "snapshot" in output_rules and "without choosing another directory" in output_rules
        assert "@output/" not in output_rules and "F:/external/exports" not in output_rules
        policy_path = root/"budget/policy.json"
        policy = json.loads(fixture_path(policy_path).read_bytes())
        pinned = policy["agents"][actor]["pinnedContext"]
        pinned.update(output_directory="D:/demo/src/report-dir",ticket_output_directory="src/report-dir")
        save(policy_path,policy)
        _, visible = sent(ep)
        output_rules = backend.forwarded[-1]["instructions"]
        assert "ticket_output_directory" in output_rules and "path_base=project" in output_rules and "@output/" not in output_rules
        assert "src/report-dir" not in output_rules and "D:/demo/src/report-dir" in str(visible)
        # A later delivery round need not expose any file creation tool.
        assert request(ep, dict(req, tools=original_tools), thread)[0] == 200
        output_rules = backend.forwarded[-1]["instructions"]
        assert "path_base=project" in output_rules and "ticket_output_directory" not in output_rules
        # The same revision can refer to an external creation by its logical
        # path. The recorded receipt is not evidence of a current project file.
        identity_file = private/"identity.json"
        identity = json.loads(fixture_path(identity_file).read_bytes())
        save(identity_file,dict(identity,projectRoot=str(workspace)))
        pinned.update(workspace_mode="project",project_root=str(workspace),
                      output_directory="F:/external/exports/sub",ticket_output_directory="@output/sub")
        save(policy_path,policy)
        external = "@output/sub/result.txt"
        target = "F:/external/exports/sub/result.txt"
        publication = dict(ok=True,status="added",path=external,output_path=target,version=digest(b"report"))
        for k,changes in (("valid-output",{}),("wrong-path",dict(path="@output/sub/other.txt")),
                          ("wrong-destination",dict(output_path="F:/different/result.txt")),
                          ("missing-digest",dict(version=""))):
            record = dict(publication,**changes)
            receipt(k,"ticket_create_file",23,record,args=dict(path=external,content="report"),
                    outputDirectory="F:/external/exports",outputDriveIdentity="private-drive",
                    publicationId=digest(k.encode()),summary=json.dumps(record))
        published, visible = sent(ep)
        matches = [e for e in published["edits"] if e["path"]==external]
        assert len(matches)==1 and matches[0]["call_id"]=="valid-output" and matches[0]["output_path"]==target
        assert matches[0]["version"]==publication["version"] and not matches[0]["current"]
        assert "private-drive" not in str(visible) and "@output/" in backend.forwarded[-1]["instructions"]
        pinned["output_directory"]="F:/different/sub"
        save(policy_path,policy)
        assert target not in str(sent(ep)[1])
        save(identity_file,identity)
        pinned.pop("workspace_mode")
        pinned.pop("project_root")
        pinned.pop("ticket_output_directory")
        pinned["output_directory"] = facts["output_directory"]
        save(policy_path,policy)
        save(order_path, {**original_order, "workflowSummary":workflow_summary(2,mode="debug",stage="escalated",
            actions=["resume"],denied_tools=writes+["ticket_build"])})
        before = len(backend.forwarded)
        terminal_id = host_lookup(ep,req,thread,True,terminal=True)
        assert host_lookup(ep,req,thread,False,terminal=True) == terminal_id and len(backend.forwarded)==before
        for stale in (None,dict(workflow_summary(3)),dict(workflow_summary(2),denied_tools=[]),
                      dict(workflow_summary(2),workflow_actions=["resume"])):
            save(order_path,dict(original_order,workflowSummary=stale))
            status, response = request(ep,req,thread)
            assert status==400 and len(backend.forwarded)==before, response
        save(order_path, original_order)
        assert sent(ep)[0]["workflow"] == workflow_summary(2)
        req["tools"] = original_tools
        for i,path,offset in [(23,ledger,11),(24,ledger,12),(25,rules,20)]:
            directory(i,path,offset)
        def checkpoint(i, action, reason="Inspect a dependency boundary"):
            args = {"next":action,"reason":reason}
            respond("ticket_checkpoint",args)
            state,_ = sent(ep)
            forwarded = backend.forwarded[-1]
            assert [f["name"] for f in forwarded["tools"]] == ["ticket_checkpoint"]
            assert forwarded["tool_choice"] == "required"
            receipt(str(i),"ticket_checkpoint",i,{"ok":True,**args},args=args)
            respond()
            return state["activity"]["lookup_control"]
        for i,path,offset in [(26,ledger,12),(28,rules,20)]:
            assert checkpoint(i,"inspect")["allow_inspection"]
            for status in ("failed", "running", "cancelled", "completed"):
                receipt(f"view-{i}-{status}", "rea_inspect", i, {"ok":status=="completed"},
                        status=status, args={"view":"inventory"})
            after_menu = sent(ep)[0]
            assert after_menu["activity"]["lookup_control"]["decision"]["next"] == "inspect"
            assert not any(p["call_id"].startswith("view-") for p in after_menu["pending"])
            assert not (after_menu.get("last_failure") or {}).get("call_id", "").startswith("view-")
            assert f"view-{i}-" not in str(after_menu)
            assert {f["name"] for f in backend.forwarded[-1]["tools"]} == {"ticket_read_file","ticket_read_draft","ticket_list_directory","ticket_checkpoint","rea_inspect"}
            # Compaction omitted the original native pair. Even a non-file
            # receipt reserves its call identity privately for this turn.
            respond("rea_inspect",{"view":"inventory"})
            backend.output[0]["call_id"] = f"view-{i}-completed"
            status, failure = request(ep,req,thread)
            assert status == 400 and "output" not in failure and f"view-{i}-" not in str(failure), failure
            respond()
            directory(i+1,path,offset)
        def rejected_checkpoint(*diagnostics):
            attempts = len(backend.forwarded)
            status, body = request(ep,req,thread)
            assert status == 400, (status,body)
            assert len(backend.forwarded) == attempts + 1
            message = body["error"]["message"]
            assert body["error"]["code"]=="budget_guard" and all(part in message for part in diagnostics), message
        respond("ticket_checkpoint", {"next":"inspect","reason":"Same already observed page"})
        rejected_checkpoint("next","inspect","change","verify","report")
        verify_reason = "Check the current changes before reporting the score."
        respond("ticket_checkpoint", {"next":"verify","reason":verify_reason})
        before_report, _ = sent(ep)
        gate = before_report["activity"]["lookup_control"]
        assert (gate["stage"],gate["recent"],gate["covered"],gate["allow_inspection"]) == ("checkpoint",1,1,False), gate
        receipt("sibling-patch","ticket_apply_patch",30,{"ok":True,"status":"modified","version":"sibling"},
                ticketNumber=2)
        assert checkpoint(30,"verify",verify_reason) == gate
        respond("ticket_get_changes", {})
        verifying, _ = sent(ep, expected_output=backend.output)
        assert verifying["activity"]["lookup_control"]["decision"]["next"] == "verify"
        assert "rea_inspect" not in str(backend.forwarded[-1]["tools"])
        receipt("30-diff","ticket_get_changes",30,{"ok":True,"changes":[],"total":0,"next_offset":-1},args={})
        reason = "Evidence incomplete: the two directory listings do not establish the expected score."
        report_args = {"next":"report","reason":reason}
        respond("ticket_checkpoint",report_args)
        ordinary, _ = sent(ep, expected_output=backend.output)
        assert ordinary["activity"]["lookup_control"] == {"stage":"execute","allow_inspection":False}
        receipt("30-report","ticket_checkpoint",30,{"ok":True,**report_args},args=report_args)
        message = {"type":"message","role":"assistant","content":[{"type":"output_text","text":reason}]}
        backend.output = [message]
        reported, _ = sent(ep, expected_output=[message])
        decision = reported["activity"]["lookup_control"]["decision"]
        assert (decision["next"],decision["reason"]) == ("report",reason)
        assert reported["edits"] == before_report["edits"] and "delivery" not in reported
        ticket = reported["ticket"]
        assert (ticket["number"],ticket["revision"],ticket["latest_revision"],ticket["phase"]) == (1,2,2,"running")
        order = json.loads(fixture_path(root/"collaborations/1.json").read_bytes())
        assert [e["action"] for e in order["events"]] == ["create","accept"]
        assert {f["name"] for f in backend.forwarded[-1]["tools"]} == {"collaboration_request","ticket_checkpoint"}
        print("PASS: repeated directory queries, sibling receipt ignored, incomplete report returned; ticket 1 revision 2 remains running")
        respond()
        directory(31,ledger,12,"new-inventory.txt")
        assert "lookup_control" not in sent(ep)[0]["activity"]
        # Repeating a shell request with identical output and a trusted unchanged checkout is observable too.
        shell_args = {"command":"read the selected record"}
        for i in range(32,38):
            receipt(str(i),"run_isolated_command",i,"an unchanged observation",workspaceChanged=False,args=shell_args)
        assert checkpoint(38,"verify")["covered"] >= 3
        receipt("unknown-shell","run_isolated_command",39,"workspaceChanged=false",args=shell_args)
        assert "lookup_control" not in sent(ep)[0]["activity"]
        def green(i, candidate, reused=False):
            target = dict(system="cmake",cwd="library")
            if not reused:
                assert publish_build(str(i),target)==candidate
            receipt(str(i),"ticket_build",i,dict(target,ok=True,kind="build",exit_code=0,candidate_version=candidate,
                reused=reused,evidence_kind="prior_success" if reused else "executed",
                original_call_id=str(i-1 if reused else i)),args=target,processCandidate=candidate)
        green(40,candidate_version())
        green(41,candidate_version(),reused=True)
        assert "lookup_control" not in sent(ep)[0]["activity"]
        fixture_path(workspace/"build-trigger.txt").write_bytes(b"changed")
        green(42,candidate_version())
        respond("ticket_checkpoint",{"next":"report","reason":"Candidate built"})
        backend.output += [{**backend.output[0],"call_id":"conflicting-choice"}]
        rejected_checkpoint("只能选择一个后续动作")
        handoff = checkpoint(43,"report")
        assert handoff["trigger"] == "handoff" and handoff["waiting_for_slot"] == [2] and handoff["build_call_id"] == "42"
        assert sent(ep)[0]["activity"]["lookup_control"]["decision"]["next"] == "report"
        receipt("shell-after-report","run_isolated_command",44,"ordinary receipt",args=shell_args)
        for i in range(45,61):
            receipt(str(i),"run_isolated_command",i,"distinct observed result "+str(i),workspaceChanged=False,
                    args={"command":"inspect table "+str(i)})
        review = checkpoint(61,"change")
        assert review["trigger"] == "evidence_review" and review["observations"] == 16
        assert review["covered"] == 0 and review["allow_inspection"]
        state,_ = sent(ep)
        assert state["activity"]["lookup_control"]["preparatory_read"]
        assert {f["name"] for f in backend.forwarded[-1]["tools"]} == {
            "ticket_read_file","ticket_read_draft","ticket_apply_patch","ticket_checkpoint"}
        page(62,400,405,"version2")
        state,_ = sent(ep)
        assert state["activity"]["lookup_control"]["decision"]["next"] == "change"
        assert not state["activity"]["lookup_control"]["preparatory_read"]
        draft, = state["saved_drafts"]
        assert draft["path"] == "src/score.cpp" and draft["kind"] == "file"
        assert {f["name"] for f in backend.forwarded[-1]["tools"]} == {
            "ticket_read_file","ticket_read_draft","ticket_apply_patch","ticket_checkpoint"}
        receipt("change-done","ticket_apply_patch",63,{"ok":True,"status":"modified","version":"written"},
                args={"path":draft["path"],"draft_id":draft["draft_id"]})
        recovered, _ = sent(ep)
        assert not recovered["saved_drafts"] and "lookup_control" not in recovered["activity"]
        # A restart should restore the latest chunk handle, without copying its body into the prompt.
        previous = None
        for index, kind in enumerate(("more", "replacement"), 1):
            key = f"stage-{index}"
            handle = digest("\0".join((thread,receipt_turn,key)).encode())
            staged = {"path":draft["path"],"draft_id":handle,"kind":kind,"parts":index,"bytes":index*13}
            receipt(key,"ticket_stage_text",63+index,dict(staged,ok=True),
                    args={"path":draft["path"],"text":"STAGED-SECRET","kind":kind,
                          **({"previous_id":previous} if index>1 else {})})
            restored, actual_input = sent(ep)
            assert restored["saved_drafts"] == [staged] and "STAGED-SECRET" not in json.dumps(actual_input)
            previous = handle
        receipt("staged-done","ticket_apply_patch",66,{"ok":True,"status":"modified","version":"changed"},
                args={"path":draft["path"],"draft_id":handle})
        assert not sent(ep)[0]["saved_drafts"]
        receipt("lost-write","ticket_apply_patch",67,{"ok":False,"code":"WRITE_OUTCOME_UNKNOWN"},status="unknown",
                args={"path":draft["path"],"new_text":"DO-NOT-REPLAY"})
        uncertain, _ = sent(ep)
        assert not uncertain["saved_drafts"] and not uncertain["edits"][-1]["current"]
        assert any(p.get("outcome") == "read_current_file_before_retry" and p["path"] == draft["path"]
                   for p in uncertain["pending"])
        receipt("off-root-read","ticket_read_file",68,{"ok":True,"path":draft["path"],"version":"changed",
                "lines":[{"number":1,"text":"verified","truncated":False}]},args={"path":draft["path"]},
                cwd=str(root/"other-workspace"))
        # A receipt against a different root cannot confirm the outcome.
        assert any(p["call_id"] == "lost-write" for p in sent(ep)[0]["pending"])
        receipt("verified-read","ticket_read_file",69,{"ok":True,"path":draft["path"],"version":"changed",
                "lines":[{"number":1,"text":"verified","truncated":False}]},args={"path":draft["path"]})
        assert not any(p["call_id"] == "lost-write" for p in sent(ep)[0]["pending"])
        req["tools"] = previous_tools
        req["input"]=[*old, {"type":"compaction","encrypted_content":"opaque"}]
        state, forwarded = sent(ep)
        assert state["ticket"]["number"]==1 and all(x.get("type")!="compaction" for x in forwarded)
        req["client_metadata"]["x-codex-turn-metadata"]=json.dumps({"turn_id":"other-turn"})
        assert sent(ep)[0] is None

    # A synthetic pricing component supplies two disjoint source pages and a much
    # larger discovery result. Inspect the actual outgoing Responses payload at the peer.
    original_thread, thread = thread, "pricing-thread"
    req["tools"] = [{"type":"function","name":"collaboration_inbox"}]
    source = fixture_path(workspace/"src/pricing.cpp")
    source.parent.mkdir(parents=True, exist_ok=True)
    lines = ["constexpr int tax = 4;", "int price(int n) {", "    return n * tax;", "}",
             "// deliberately unobserved", "int round_up = 0;"]
    source.write_bytes(("\n".join(lines)+"\n").encode())
    sha = digest(source.read_bytes())
    history = hist[:3]
    req["input"] = history
    req["client_metadata"]["x-codex-turn-metadata"] = json.dumps({"turn_id":"resume"})
    policy_path = root/"budget/policy.json"
    policy = json.loads(fixture_path(policy_path).read_bytes())
    policy["agents"][actor].update(target=16384, budgetPolicy=dict(window=16384,reserve=4096,margin=8))
    policy["agents"][actor]["thread"] = thread
    save(policy_path,policy)
    backend.counted = []

    def record(key, name, tm, args, body):
        receipt(key,name,tm,body,args=args,
                status="failed" if body.get("ok") is False else "completed",
                **(dict(processCandidate=body["candidate_version"]) if name=="ticket_build" else {}))
        history.extend([{"type":"function_call","name":name,"call_id":key,"arguments":json.dumps(args)},
                        {"type":"function_call_output","call_id":key,"output":[
                            {"type":"input_text","text":"Wall time: 0.01 seconds\nOutput:"},
                            {"type":"input_text","text":json.dumps(body)}]}])
    def page(key, tm, start, end):
        path = "src/pricing.cpp"
        record(key,"ticket_read_file",tm,{"path":path,"start_line":start,"line_count":end-start+1},
               {"ok":True,"path":path,"version":sha,"next_line":end+1 if end<len(lines) else 0,
                "lines":[{"number":i,"text":lines[i-1],"truncated":False} for i in range(start,end+1)]})
    page("price-a",20,1,4)
    page("price-a2",21,1,4)
    page("price-b",22,6,6)
    # The missing line exists at the same path and SHA, but these receipts belong to another ticket or workspace.
    for key, scope in (("other-ticket", {"ticketNumber": 2}), ("other-workspace", {"workspaceId": "other"}),
                       ("other-root", {"cwd": str(root / "other-workspace")})):
        receipt(key, "ticket_read_file", 22, {"ok": True, "path": "src/pricing.cpp", "version": sha,
                "lines": [{"number": 5, "text": lines[4], "truncated": False}]},
                args={"path": "src/pricing.cpp", "start_line": 5, "line_count": 1}, **scope)
    paths = ["fixtures/" + str(i) + "/" + "long-name-" * 13 + ".txt" for i in range(100)]
    record("find","ticket_find_files",23,{"path":"fixtures","pattern":"*.txt"},
           {"ok":True,"path":"fixtures","matches":paths,"truncated":False})
    for i in range(4):
        record(f"list-{i}","ticket_list_directory",24+i,{"path":f"fixtures/{i}"},{"ok":True,"entries":[]})
    with relay_process(script,root,backend) as ep:
        before = len(backend.forwarded)
        status, refusal = request(ep,req,thread)
        assert status == 400 and refusal["error"]["code"] == "context_length_exceeded", refusal
        assert len(backend.forwarded)==before and paths[-1] in str(backend.counted[-1]["input"])
        # With a sufficiently large native window every tool pair must reach the provider unchanged.
        policy["agents"][actor].update(target=65536, budgetPolicy=dict(window=65536,reserve=4096,margin=8))
        save(policy_path,policy)
        state, inputs = sent(ep)
        assert count(backend.forwarded[-1]) + 4096 + 8 <= 65536
        assert backend.counted[-1]["input"] == inputs
        match = next(x for x in state["reads"] if x["path"] == "src/pricing.cpp")
        assert match["version"] == sha and match["observed_ranges"] == [[1,4],[6,6]]
        assert match["exact_excerpts"] == [
            {"start_line":1,"end_line":4,"text":"\n".join(lines[:4])},
            {"start_line":6,"end_line":6,"text":lines[5]}]
        results = {i["call_id"]:i["output"] for i in inputs if i.get("call_id") and i.get("type")=="function_call_output"}
        assert results["price-a"]==results["price-a2"]
        assert json.loads(results["find"][-1]["text"])["matches"]==paths
        assert lines[4] not in json.dumps(inputs), "Another ticket or workspace supplied the missing source line"
        req["input"] = [{"type":"compaction","encrypted_content":"opaque"}]
        policy["agents"][actor].update(target=16384, budgetPolicy=dict(window=16384,reserve=4096,margin=8))
        save(policy_path,policy)
        restored, _ = sent(ep)
        assert count(backend.forwarded[-1]) + 4096 + 8 <= 16384 and match in restored["reads"]
        # A file changed outside the previous receipt cannot provide exact text for an edit.
        source.write_bytes(b"constexpr int tax = 9;\n")
        stale, inputs = sent(ep)
        assert not stale["reads"] and "constexpr int tax = 4;" not in str(inputs)
        new_sha = digest(source.read_bytes())
        record("edit-price","ticket_apply_patch",28,{"path":"src/pricing.cpp","expected_version":sha,
               "old_text":lines[0],"new_text":"constexpr int tax = 9;"},
               {"ok":True,"status":"modified","version":new_sha})
        policy["agents"][actor].update(target=65536, budgetPolicy=dict(window=65536,reserve=4096,margin=8))
        save(policy_path,policy)
        req["input"] = history
        edited, inputs = sent(ep)
        assert edited["edits"][-1]["version"] == new_sha and not edited["reads"]
        assert inputs[-len(history):]==history and sha not in str(edited["reads"])
        # Exact source reads survive a build and an unrelated live edit.
        sha, lines = new_sha, ["constexpr int tax = 9;"]
        page("new-price",29,1,1)
        candidate = publish_build("build-price",default_build)
        receipt("build-price","ticket_build",30,dict(default_build,ok=True,kind="build",exit_code=0,
                original_call_id="build-price",candidate_version=candidate,reused=False,evidence_kind="executed"),
                args=default_build,processCandidate=candidate)
        req["input"] = [{"type":"compaction","encrypted_content":"opaque"}]
        rebuilt, _ = sent(ep)
        assert rebuilt["last_build"]["current"] and rebuilt["reads"][0]["exact_excerpts"][0]["text"] == lines[0]
        def lookups(tm):
            for i, (name, args, key) in enumerate((
                    ("ticket_list_directory", {}, "entries"), ("ticket_search_text", {"query":"price"}, "matches"),
                    ("ticket_find_files", {"pattern":"*.cpp"}, "matches"))):
                record(f"lookup-{tm+i}",name,tm+i,{"path":f"fixtures/{tm}", **args},{"ok":True,key:[]})
        lookups(31)
        assert len(sent(ep)[0]["recent_discovery_pages"]) == 3
        fixture_path(workspace/"api.hpp").write_bytes(b"next")
        receipt("unrelated-live-edit","ticket_apply_patch",34,{"ok":True,"status":"modified","version":digest(b"next")},
                args={"path":"api.hpp"})
        clean, _ = sent(ep)
        assert clean["reads"] == rebuilt["reads"] and "recent_discovery_pages" not in clean
        clock_ms = fixture_path(workspace/"api.hpp").stat().st_mtime_ns//1_000_000 + 1
        lookups(clock_ms)
        assert len(sent(ep)[0]["recent_discovery_pages"]) == 3
        save(private/"imports.json", {"files":{"api.hpp":"next"},"pending":{"path":"src/pricing.cpp"}})
        before = len(backend.forwarded)
        assert request(ep,req,thread)[0]>=400 and len(backend.forwarded)==before
        fixture_path(private/"imports.json").unlink()
        source.write_bytes(b"constexpr int tax = 12;\n")
        assert not sent(ep)[0]["reads"]

        # Actual Qt receipt shapes, a failed compile buried in verbose build output,
        # then the next turn and an opaque history restoration.
        history = hist[:3]
        req["input"] = history
        report_lines = ["compiling fixture target " + str(i) + "."*130 for i in range(180)]
        report_lines[80:82] = ["src/pricing.cpp(12,7): error: missing rate", "src/tax.cpp:6:3: undefined symbol"]
        failure = {"ok":False,"kind":"build","system":"cmake","cwd":"src","exit_code":1,
                   "candidate_version":digest(b"broken-candidate"),"output":"\n".join(report_lines),"truncated":True}
        tm = clock_ms + 100
        record("pricing-red","ticket_build",tm,{"cwd":"src","system":"cmake"},failure)
        for i in range(2):
            record("changes-"+str(i),"ticket_get_changes",tm+1+i,{},{"ok":True,"changes":[]})
        failed, inputs = sent(ep)
        build = failed["last_build"]
        assert build["call_id"] == "pricing-red" and build["exit_code"] == 1
        assert not build["current"] and build["current_unknown"] and failed["last_build_attempt"]["call_id"]=="pricing-red"
        assert failed["last_failure"]["exit_code"] == 1 and "tool_failed" not in str(failed["last_failure"])
        assert build["candidate_version"] == digest(b"broken-candidate")
        notes = build["diagnostics"]
        assert notes["source_truncated"] and len(notes["lines"]) + notes["omitted_lines"] == 180
        assert {"line":81,"text":report_lines[80]} in notes["lines"] and {"line":82,"text":report_lines[81]} in notes["lines"]
        trimmed = next(i["output"] for i in inputs if i.get("call_id")=="pricing-red" and i["type"]=="function_call_output")
        assert json.loads(trimmed[-1]["text"]) == failure and backend.counted[-1]["input"] == inputs
        req["input"] = [{"type":"compaction","encrypted_content":"opaque"}]
        assert sent(ep)[0]["last_build"] == build
        args = {"path":"src/pricing.cpp"}
        record("failed-write","ticket_apply_patch",tm+3,args,{"ok":False,"code":"CONTEXT_MISMATCH",
               "message":"old_text must identify exactly one range.","path":args["path"]})
        write = sent(ep)[0]["last_failure"]
        assert write["call_id"]=="failed-write" and write["code"]=="CONTEXT_MISMATCH" and "exactly one" in write["message"]
        record("fixed-write","ticket_apply_patch",tm+4,args,{"ok":True,"status":"modified","version":"fixed"})
        repaired = sent(ep)[0]
        assert not repaired["last_build"]["current"] and repaired["last_failure"]["call_id"]=="pricing-red",repaired
        assert repaired["unresolved_build_count"]==1 and repaired["unresolved_build_failures"]==[repaired["last_failure"]]
        fixed = publish_build("pricing-green",dict(cwd="src",system="cmake"))
        record("pricing-green","ticket_build",tm+5,{"cwd":"src","system":"cmake"},
               {**failure,"ok":True,"exit_code":0,"candidate_version":fixed,"output":"success",
                "original_call_id":"pricing-green","evidence_kind":"executed","reused":False})
        verified = sent(ep)[0]
        assert verified["last_failure"] is None and not verified.get("unresolved_build_count"),verified
        assert verified["build_failure_history"][-1]["call_id"]=="pricing-red",verified
        passed = verified["last_build"]
        assert passed["call_id"]=="pricing-green" and passed["current"] and "diagnostics" not in passed

    # Two large pages compete for the same file's pinned-source allowance. The
    # earlier page holds a searched patch site. Opaque compaction removes both
    # raw outputs, so the actual request must still contain the site's exact text.
    thread = "paged-repair-thread"
    policy["agents"][actor].update(thread=thread,target=16384,budgetPolicy=dict(window=16384,reserve=4096,margin=8))
    save(policy_path,policy)
    lines = [f"    int field_{n} = read_value({n});" for n in range(1,282)]
    source.write_bytes(("\n".join(lines)+"\n").encode())
    sha = digest(source.read_bytes())
    history = hist[:3]
    record("patch-site","ticket_search_text",1,{"path":"src/pricing.cpp","query":"field_53"},
           {"ok":True,"matches":[{"path":"src/pricing.cpp","line":53}]})
    page("early-page",2,40,159)
    page("later-page",3,159,281)
    record("change-here","ticket_checkpoint",4,{"next":"change","reason":"Correct the public value."},
           {"ok":True,"next":"change","reason":"Correct the public value."})
    original_tools = req["tools"]
    req["tools"] = [*original_tools, {"type":"function","name":"ticket_apply_patch"},
                    {"type":"function","name":"ticket_read_file"}]
    req["input"]=[{"type":"compaction","encrypted_content":"wide pages"}]
    req["client_metadata"]["x-codex-turn-metadata"]=json.dumps({"turn_id":"resume"})
    with relay_process(script,root,backend) as ep:
        pinned, inputs = sent(ep)
        assert pinned["activity"]["lookup_control"]["decision"]["next"]=="change"
        match, = pinned["reads"]
        assert match["version"]==sha and match["observed_ranges"]==[[40,281]]
        excerpts = match["exact_excerpts"]
        assert any(e["start_line"]<=52 and e["end_line"]>=60 for e in excerpts)
        assert any(e["start_line"]<=159<=e["end_line"] for e in excerpts)
        assert all(e["text"]=="\n".join(lines[e["start_line"]-1:e["end_line"]]) for e in excerpts)
        assert sum(len(e["text"])+1 for e in excerpts)<=960
        assert sum(e["end_line"]-e["start_line"]+1 for e in excerpts)<=48
        assert backend.counted[-1]["input"]==inputs and "wide pages" not in str(inputs)

        # Qt marks an overlong line in each receipt. A second copy still cannot supply its missing tail.
        path = "src/truncated.cpp"
        tail = "SYNTHETIC-UNOBSERVED-TAIL"
        text = "x" * 600 + tail
        data = ("  first\n" + text + "\n\tlast\nunread\n").encode()
        fixture_path(workspace / path).write_bytes(data)
        args = {"path": path, "start_line": 1, "line_count": 3}
        body = {"ok": True, "path": path, "version": digest(data), "next_line": 4, "lines": [
            {"number": 1, "text": "  first", "truncated": False},
            {"number": 2, "text": text[:600] + "…", "truncated": True},
            {"number": 3, "text": "\tlast", "truncated": False}]}
        for i in (30, 31):
            receipt(f"long-line-{i}", "ticket_read_file", i, body, args=args)
        pinned, inputs = sent(ep)
        long_source = next(r for r in pinned["reads"] if r["path"] == path)
        assert long_source["observed_ranges"] == [[1, 3]] and long_source["replayed_ranges"] == [[1, 1], [3, 3]], long_source
        assert long_source["exact_excerpts"] == [{"start_line": 1, "end_line": 1, "text": "  first"},
                                                 {"start_line": 3, "end_line": 3, "text": "\tlast"}], long_source
        assert tail not in json.dumps(inputs)

        # Retain native tool history while more files are read than the pinned summary can display.
        # Invalidate current evidence without rewriting the immutable historical call/output pair.
        thread = "rotation-thread"
        policy["agents"][actor].update(thread=thread,target=0,budgetPolicy=dict(window=131072,reserve=4096,margin=8))
        save(policy_path, policy)
        req["input"] = history = hist[:3]
        req["tools"] = original_tools
        for i in range(10):
            path = f"src/source-{i}.txt"
            text = f"synthetic source {i} before replacement"
            data = (text + "\n").encode()
            fixture_path(workspace / path).write_bytes(data)
            record(f"source-{i}", "ticket_read_file", i+1, {"path": path, "start_line": 1, "line_count": 1},
                   {"ok": True, "path": path, "version": digest(data), "next_line": 0,
                    "lines": [{"number": 1, "text": text, "truncated": False}]})
        _, inputs = sent(ep)
        original = "synthetic source 0 before replacement"
        assert original in json.dumps(inputs)
        fixture_path(workspace / "src/source-0.txt").write_bytes(b"changed outside the active turn\n")
        refreshed, inputs = sent(ep)
        assert all(r["path"] != "src/source-0.txt" for r in refreshed["reads"])
        assert original not in json.dumps(refreshed) and inputs[-len(history):]==history
        req["input"] = [{"type":"compaction","encrypted_content":"rotated"}]
        refreshed, inputs = sent(ep)
        assert original not in json.dumps(inputs) and "src/source-0.txt" not in str(refreshed["reads"])

    req["tools"] = original_tools
    thread = original_thread
    policy["agents"][actor].update(thread=thread,target=0,budgetPolicy=dict(window=131072,reserve=4096,margin=8))
    save(policy_path,policy)
    # The same actor can own a sub-ticket as requester while serving its own.
    # A review must see the immutable delivery at its nominated revision only.
    other = {**boundary, "kind":"review", "number":2, "revision":3, "event_id":"review-2",
             "responder":"tests", "requester":actor}
    old = {"action":"deliver","actor":"tests","snapshot":"immutable-v1","paths":["tests/test.cpp"],"note":"Test score"}
    newer = {**old, "snapshot":"unreviewed-v2", "note":"later delivery"}
    save(root/"collaboration-dispatch.json", {"version":1,"turns":[],"jobs":[job, {**job,"eventId":"review-2","kind":"review",
         "number":2,"revision":3,"turn":"review-turn"}]})
    save(root/"collaborations/2.json", {**other, "title":"Verify score", "acceptance":"expect 9",
         "parentNumber":1,"parentRevision":2,"events":[{"action":"create"},{"action":"accept"},old,{"action":"return"},newer]})
    req["input"]=[{"type":"compaction","encrypted_content":"review"}]
    req["client_metadata"]["x-codex-turn-metadata"]=json.dumps({"turn_id":"review-turn"})
    with relay_process(script,root,backend) as ep:
        state, inputs = sent(ep)
        assert state["ticket"]["kind"]=="review" and state["ticket"]["parent"]=={"number":1,"revision":2}
        assert state["delivery"]=={"version":1,"snapshot":"immutable-v1","files":["tests/test.cpp"],
                                    "submitted_by":"tests","note":"Test score"}
        assert not {"edits", "last_build", "last_failure", "pending"}.intersection(state)
        assert "unreviewed-v2" not in str(inputs) and "src/score.cpp" not in str(inputs)
        # Verify an active review. Its immutable delivery version comes from the host journal.
        save(root/"collaborations/2.json", {**other,"title":"Verify score","acceptance":"expect 9",
             "events":[{"action":"create"},{"action":"accept"},old]})
        receipt_item = {"type":"function_call_output","name":"gamesprout_collaboration_event",
                        "output":json.dumps({**other,"delivery_version":1})}
        lookup = {**req,"input":[receipt_item],"tools":[{"type":"function","name":"collaboration_inbox"},checkpoint_tool]}
        review_call = host_lookup(ep,lookup,thread,True)
        assert json.loads(review_call["arguments"])=={"number":2,"delivery_version":1}
        assert review_call["call_id"] != initial["call_id"]
        reviewing = {**lookup,"input":[receipt_item,review_call,{"type":"function_call_output",
                     "call_id":review_call["call_id"],"output":"Review delivery version 1"}]}
        assert request(ep,reviewing,thread)[0] == 200
        assert "ticket_checkpoint" not in {f["name"] for f in backend.forwarded[-1]["tools"]}
        backend.output = [{"type":"function_call","name":"ticket_checkpoint","call_id":"review-step",
                           "arguments":json.dumps({"next":"report","reason":"Review must stay read-only."})}]
        assert request(ep,reviewing,thread)[0] == 400
        backend.output = []
        receipt_item["output"] = json.dumps({**other,"delivery_version":2})
        assert request(ep,lookup,thread)[0]==400

    # Return evidence reaches the original executor even after cold context compaction.
    # A sibling's independent defect report must never be copied with its status.
    repair = {**job,"eventId":"repair-1","revision":5,"turn":"repair-turn","resumedFrom":""}
    note = "R1 returned no score on the public path."
    events = [{"action":"create"},{"action":"accept"},{"action":"deliver","actor":actor,"note":"sent v1"},
              {"action":"sign"},{"action":"reopen","note":note,"signedDeliveryVersion":1}]
    save(root/"collaboration-dispatch.json",{"version":1,"turns":[],"jobs":[repair]})
    save(root/"collaborations/1.json",dict(boundary,title="Fix score",acceptance="expect 9",origin=origin,events=events))
    save(root/"collaborations/2.json",{**sibling,"events":[*events[:-1],{**events[-1],"note":"PRIVATE-SIBLING-DEFECT"}]})
    ReceiptManifest(root,"demo",actor,1,5,"snapshot")
    req["input"]=[{"type":"compaction","encrypted_content":"reopened"}]
    req["client_metadata"]["x-codex-turn-metadata"]=json.dumps({"turn_id":"repair-turn"})
    with relay_process(script,root,backend) as ep:
        state, inputs = sent(ep)
        assert state["ticket"]["responder"]==actor and state["ticket"]["revision"]==5
        assert state["return_reason"]==note and state["delivery"]["version"]==1
        assert state["sibling_assignments"][0]["status"]=="returned" and "PRIVATE-SIBLING" not in str(inputs)

    # The ledger advances before the model finishes its original tool-calling turn.
    # A matching terminal receipt can finish that turn, but it cannot reopen its tool catalog.
    with relay_process(script,root,backend) as ep:
        for action in ("deliver","sign","return"):
            review = action != "deliver"
            number, rev = (2,3) if review else (1,2)
            env = {**(other if review else boundary),"delivery_version":int(review)}
            key, turn = "final-"+action, "closing-"+action
            op = "dynamic:" + digest(json.dumps([actor,thread,turn,key],separators=(",",":")).encode())
            events = [{"action":"create"},{"action":"accept"}] + ([old] if review else [])
            history = [{"type":"function_call_output","name":"gamesprout_collaboration_event","output":json.dumps(env)},
                {"type":"function_call","name":"collaboration_inbox","arguments":json.dumps({"number":number}),"call_id":"in"},
                {"type":"function_call_output","output":"inbox","call_id":"in"}]
            call = {"type":"function_call","name":"collaboration_request","arguments":json.dumps({"action":action}),"call_id":key}
            req["client_metadata"]["x-codex-turn-metadata"] = json.dumps({"turn_id":turn})
            if not review:
                # Supply a local file and the durable receipt format consumed by the relay.
                path, line = "src/pricing.cpp", 53
                data = fixture_path(workspace/path).read_bytes()
                evidence = data.decode().splitlines()[line-1]
                active = {**env,"title":"Inventory the score source","acceptance":"Report the declaration on line 53",
                          "events":events,"workflowSummary":workflow_summary(len(events))}
                order_file = root/f"collaborations/{number}.json"
                save(order_file,active)
                save(root/"collaboration-dispatch.json",{"version":1,"turns":[],"jobs":[{**job,"turn":turn,"resumedFrom":""}]})
                receipt("inventory-source","ticket_read_file",70,{"ok":True,"path":path,"version":digest(data),
                        "lines":[{"number":line,"text":evidence,"truncated":False}]},turn=turn,
                        args={"path":path,"start_line":line,"line_count":1})
                req["input"] = history
                req["tools"] = specs
                args = {"next":"report","reason":"The requested declaration is present in the observed source."}
                choice = {"type":"function_call","name":"ticket_checkpoint",
                          "call_id":"inventory-step","arguments":json.dumps(args)}
                backend.output = [choice]
                ordinary, _ = sent(ep, expected_output=[choice])
                assert "lookup_control" not in ordinary["activity"]
                assert any(read["path"] == path and read["version"] == digest(data) and
                           any(excerpt["text"] == evidence for excerpt in read["exact_excerpts"])
                           for read in ordinary["reads"]), ordinary["reads"]
                confirmation = {"ok":True,**args}
                history.extend([choice,{"type":"function_call_output","call_id":choice["call_id"],"output":json.dumps(confirmation)}])
                receipt("other-order-step","ticket_checkpoint",71,confirmation,turn=turn,args=args,ticketNumber=2)
                backend.output = []
                assert "lookup_control" not in sent(ep)[0]["activity"]
                receipt("failed-inventory-step","ticket_checkpoint",71,confirmation,turn=turn,args=args,status="failed")
                assert "lookup_control" not in sent(ep)[0]["activity"]
                receipt(choice["call_id"],"ticket_checkpoint",72,confirmation,turn=turn,args=args)
                note = f"{path}:{line} declares {evidence.strip()}"
                call.update(arguments=json.dumps({
                    "action":"deliver","number":number,"revision":rev,"note":note}))
                backend.output = [call]
                reporting, _ = sent(ep, expected_output=[call])
                control = reporting["activity"]["lookup_control"]
                assert control["stage"] == "act" and control["decision"] == {**args,"call_id":choice["call_id"]}
                assert reporting["ticket"]["phase"] == "running" and "delivery" not in reporting
                assert {f["name"] for f in backend.forwarded[-1]["tools"]} == {"collaboration_request","ticket_checkpoint"}
                assert json.loads(fixture_path(order_file).read_bytes()) == active
            # Seed the collaboration event as a separate executor acknowledgement.
            events.append({"action":action,"actor":actor,"operation":op,**({"note":note} if not review else {})})
            save(root/f"collaborations/{number}.json", {**env,"events":events})
            save(root/"collaboration-dispatch.json", {"version":1,"jobs":[], "turns":[{"unfinished":False,"owner":actor,"turn":turn,
                 "number":number,"revision":rev,"kind":env["kind"],"eventId":env["event_id"]}]})
            ack = {"number":number,"revision":rev+1,"delivery_version":1,"requester":env["requester"],
                       "responder":env["responder"],"status":{"deliver":"delivered","sign":"signed","return":"returned"}[action]}
            req["input"] = [*history,call,
                {"type":"function_call_output","output":[{"type":"input_text","text":"Wall time: 0.2 seconds\nOutput:"},
                                                         {"type":"input_text","text":json.dumps(ack)}],"call_id":key}]
            req["tools"] = [{"type":"function","name":n} for n in ("collaboration_inbox","collaboration_request","ticket_build")]
            req["tools"].append(checkpoint_tool)
            before = len(backend.forwarded)
            backend.output = [{"type":"function_call","name":"ticket_build","call_id":"forbidden","arguments":"{}"}]
            response_id = host_lookup(ep,req,thread,False,terminal=True)
            assert host_lookup(ep,req,thread,True,terminal=True)==response_id and len(backend.forwarded)==before
            backend.output = []
            current_output = req["input"][-1]["output"]
            for invalid in ("tool failed",json.dumps({**ack,"revision":rev}),json.dumps({**ack,"status":"error"})):
                req["input"][-1]["output"]=invalid
                assert request(ep,req,thread)[0] == 400
            req["input"][-1]["output"]=current_output
            req["input"][-2]["namespace"]="different_project"
            assert request(ep,req,thread)[0] == 400
            del req["input"][-2]["namespace"]
            req["input"][-2]["call_id"] = req["input"][-1]["call_id"] = "forged-call"
            assert request(ep,req,thread)[0] == 400
            assert len(backend.forwarded)==before
            if action=="deliver":
                # An active assignment with no durable delivery still reaches inference.
                save(root/"collaborations/1.json",{**env,"title":"Active work","acceptance":"Confirm",
                                                   "events":events[:-1]})
                save(root/"collaboration-dispatch.json",{"version":1,"turns":[],"jobs":[{**job,"turn":turn,"resumedFrom":""}]})
                req["input"][-2]["call_id"]=req["input"][-1]["call_id"]=key
                assert request(ep,req,thread)[0]==200 and len(backend.forwarded)==before+1
                print("PASS: voluntary report used the matching local checkpoint receipt; delivery note and terminal receipt verified")


if __name__ == "__main__":
    # Keep the cleanup root extended too, so shutil can walk the same test files on Windows.
    with tempfile.TemporaryDirectory(dir=fixture_path(Path(tempfile.gettempdir()))) as directory, ThreadingHTTPServer(("127.0.0.1",0),Backend) as backend:
        root = Path(directory)
        if os.name == "nt":
            name = str(root)
            root = Path("\\\\" + name[8:] if name.startswith("\\\\?\\UNC\\") else name.removeprefix("\\\\?\\"))
            while len(str(root / "budget/policy.json")) <= 270:
                root /= "model-runtime-with-long-work-order-identifiers"
            # The Qt JSON and its policy argument both use normal absolute spelling.
            assert not str(root).startswith("\\\\?\\")
        backend.forwarded=[]
        backend.counted=[]
        threading.Thread(target=backend.serve_forever,daemon=True).start()
        try:
            exercise_session_work(Path(sys.argv[1]).resolve(),root,backend)
            exercise(Path(sys.argv[1]).resolve(),root,backend)
        finally:
            backend.shutdown()
    print("PASS: native work context, stage compaction, stale build, exact scope and process restart")
