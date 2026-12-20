"""Send normal desktop chats through the native protocol and the deployed, thread-bound relay."""
import hashlib
import json
import os
from collections import deque
from NativeToolsFixture import actor_for, catalog, host_state, local_shell, projected_menu
from http.server import ThreadingHTTPServer
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import uuid
from urllib.parse import urlsplit
from NativeHistoryFixture import NativeHistory, PAGES

from CheckModelSettingsRelay import Backend, SHARED_MODEL, request
from TestPluginFixture import temporary_plugins


def save(path, value):
    path.write_text(json.dumps(value, indent=2), encoding="utf-8")


pending = deque()


def invoke(thread, turn, name, args, *, call=None, success=True, **extra):
    key = "request-" + uuid.uuid4().hex
    params = dict(threadId=thread, turnId=turn, tool=name, arguments=args, callId=call or uuid.uuid4().hex, **extra)
    print(json.dumps(dict(id=key, method="item/tool/call", params=params)), flush=True)
    for line in sys.stdin.buffer:
        reply = json.loads(line)
        if reply.get("id") != key:
            pending.append(reply)
            continue
        result = reply["result"]
        assert result["success"] is success, (name,result)
        item, = result["contentItems"]
        assert item["type"] == "inputText" and item["text"]
        return item["text"]
    raise AssertionError(("Missing dynamic tool result",name))


EDIT_TOOLS = {"create_file", "edit_file"}


def seed_running_ticket(root, profile):
    # Reopen the component on an isolated turn before the driver sends child-resumed.
    index = json.loads((profile / "sessions.json").read_bytes())
    worker, = [s for s in index["sessions"] if s["parentSessionId"]]
    owner, main = worker["id"], worker["parentSessionId"]
    index["selected"]["p"] = owner
    save(profile / "sessions.json", index)
    orders = profile / "collaborations"
    orders.mkdir(exist_ok=True)
    events = [{"action": action, "actor": actor, "operation": "route-" + action,
               "received": True, "paths": [], "createdMs": i}
              for i, (action, actor) in enumerate((("create", main), ("accept", owner)), 1)]
    save(orders / "1.json", {"version": 1, "number": 1, "project": "p", "requester": main, "responder": owner,
                             "title": "Route test", "acceptance": "Check tools", "events": events,
                             "workflow":dict(mode="standard",stage="work",specRevision=0,verificationOnly=False)})
    ticket = profile / "workspaces" / hashlib.sha256(b"p").hexdigest() / "tickets" / "1"
    ticket.mkdir(parents=True)
    save(ticket / "identity.json", dict(version=1, workspaceId=str(uuid.uuid4()), projectId="p", actorId=owner,
          number=1, projectRoot=(root/"project").resolve().as_posix(), writableDirectories=worker["relativeDirectories"]))
    turn = uuid.uuid4().hex
    binding = dict(owner=owner, turn=turn, number=1, revision=2, kind="execute")
    save(profile / "collaboration-dispatch.json", {"version": 1, "turns": [dict(binding, unfinished=True)],
         "jobs": [dict(binding, phase="running", title="Route test", userStoppedTurn=turn)]})
    snapshot = root / (worker["threadId"] + ".json")
    save(snapshot, [*json.loads(snapshot.read_bytes()), {"id": turn, "status": "inProgress", "items": []}])
    return turn


def verify_ticket(root, definitions, thread, turn):
    # In-order stdio call doubles as a barrier for the active work binding.
    for name in EDIT_TOOLS:
        invoke(thread,turn,name,{"path":"denied.txt","content":"denied"},success=False)
    listed = projected_menu(root/"profile",thread,definitions)
    assert "ticket_create_file" in listed and EDIT_TOOLS.isdisjoint(listed), listed.keys()
    assert not (root / "project/denied.txt").exists()
    for label, extra in (("bad-field", {}), ("stale", {"revision": 1})):
        text = invoke(thread,turn,"collaboration_request",{"action":"deliver","delivery_version":1,**extra},
                      call=label,success=False)
        assert "delivery_version" in text, text


def verify_project_edits(root, prompt, params, turn, definitions, notify):
    coordinator = prompt.startswith("main-")
    listed = projected_menu(root/"profile", params["threadId"], definitions)
    instructions = params["collaborationMode"]["settings"]["developer_instructions"]
    path = "protocol-edit-" + prompt + ".txt"
    file = root / "project" / path

    def call(name, arguments, *, success=True, unavailable=False, turn_id=turn):
        return invoke(params["threadId"],turn_id,name,arguments,success=success and not unavailable)

    create = {"path": path, "content": "version one\n"}
    if coordinator:
        assert params["sandboxPolicy"]["type"] == "readOnly"
        assert EDIT_TOOLS.isdisjoint(listed) and all(name not in instructions for name in EDIT_TOOLS)
        call("create_file", create, unavailable=True)
        call("edit_file", {"path": path}, unavailable=True)
        assert not file.exists()
        return
    assert params["sandboxPolicy"]["type"] == "workspaceWrite"
    assert all(name in listed and name in instructions for name in EDIT_TOOLS)
    assert "expected_version" in listed["edit_file"]["inputSchema"]["required"]
    call("create_file", create, success=False, turn_id="other-turn")
    call("create_file", {**create, "root": "unassigned"}, success=False)
    assert not file.exists()
    invoke(params["threadId"],turn,"create_file",create,namespace="unregistered",success=False)
    assert not file.exists()
    invoke(params["threadId"],turn,"create_file",{**create,"root":"."},call="single-use")
    invoke(params["threadId"],turn,"create_file",dict(create,path="duplicate.txt"),call="single-use",success=False)
    assert not (root/"project/duplicate.txt").exists()
    assert file.read_bytes() == b"version one\n"
    call("create_file", {**create, "content": "overwrite"}, success=False)
    read = call("read_file", {"path": path})
    version = hashlib.sha256(file.read_bytes()).hexdigest()
    assert read.startswith("version=" + version + "\n"), read
    edit = {"path": path, "expected_version": version, "old_text": "one", "new_text": "two"}
    call("edit_file", edit)
    stale = call("edit_file", {**edit, "old_text": "two", "new_text": "stale"}, success=False)
    assert json.loads(stale)["code"] == "VERSION_CHANGED", stale
    settings = {key: params[key] for key in ("cwd", "approvalPolicy", "approvalsReviewer", "sandboxPolicy")}
    notify("thread/settings/updated", threadId=params["threadId"],
           threadSettings={**settings, "sandboxPolicy": {"type": "readOnly", "networkAccess": False}})
    # Native tool RPC and settings changes use the same ordered channel.
    call("edit_file", {**edit, "expected_version": hashlib.sha256(file.read_bytes()).hexdigest(),
                       "old_text": "two", "new_text": "forbidden"}, unavailable=True)
    notify("thread/settings/updated", threadId=params["threadId"], threadSettings=settings)
    assert file.read_bytes() == b"version two\n"


def native(root):
    # Only the test host sets this, from the adapter's actual app-server command line.
    provider = os.environ["AGENT_PROTOCOL_PROVIDER"]
    endpoint = json.loads(re.search(r'base_url=("[^"]+")', provider)[1])
    url = urlsplit(endpoint)
    assert url.hostname == "127.0.0.1" and url.port not in json.loads(os.environ["AGENT_ROUTE_UPSTREAM_PORTS"])
    phase = os.environ["AGENT_SESSION_ROUTE_PHASE"]
    recovery = os.getenv("AGENT_ROUTE_FAILURE")
    routes = {}
    catalogs = {}
    from NativeQueueFixture import NativeQueue, UnavailableQueue
    queue = NativeQueue(root, routes)
    native_history = NativeHistory(root)
    awaiting_reconciliation = set()

    def trace(method, **fields):
        with (root / "native.jsonl").open("a", encoding="utf-8") as log:
            print(json.dumps({"phase": phase, "method": method, **fields}), file=log)

    def notify(method, **params):
        print(json.dumps({"method": method, "params": params}), flush=True)

    while pending or (line := sys.stdin.buffer.readline()):
        req = pending.popleft() if pending else json.loads(line)
        if "id" not in req or "method" not in req:
            continue
        method, params = req["method"], req.get("params", {})
        result = {}
        assert method != "turn/start", "Ordinary user submission bypassed native admission"
        if method.startswith("thread/queue/"):
            actor = routes.get(params["threadId"])
            try:
                result = queue.request(method, params, actor)
            except UnavailableQueue as exc:
                print(json.dumps({"id": req["id"], "error": exc.error}), flush=True)
                continue
            if method == "thread/queue/start":
                method, params = "turn/start", params["turn"]
        if method == "environment/info":
            result = {"shell": local_shell("sh", "/fixture/sh"), "cwd": root.as_uri()}
        elif method == "config/read":
            result = {"config": {}, "origins": {}}
        elif method in ("thread/start", "thread/resume"):
            native = params["config"]
            window = native["model_context_window"]
            assert native["model_auto_compact_token_limit"] == window * 9 // 10
            assert window in (1048576, 98304) and "model_catalog_json" not in native
            assert params["modelProvider"] == "gamesprout" and params["model"] == SHARED_MODEL
            assert "baseInstructions" not in params
            actor = actor_for(root/"profile",params)
            if method == "thread/start":
                thread = uuid.uuid4().hex
                turns = []
                save(root / (thread + ".tools"),catalog(params))
            else:
                thread = params["threadId"]
                assert "dynamicTools" not in params
                turns = json.loads((root / (thread + ".json")).read_bytes())
            routes[thread] = actor
            catalogs[thread] = json.loads((root / (thread + ".tools")).read_bytes())
            trace(method, actor=actor, thread=thread, model=params["model"], window=params["config"].get("model_context_window"))
            box = {"read-only": "readOnly", "workspace-write": "workspaceWrite", "danger-full-access": "dangerFullAccess"}
            sandbox = {"type": box[params["sandbox"]]}
            if sandbox["type"] != "dangerFullAccess":
                sandbox["networkAccess"] = False
            if sandbox["type"] == "workspaceWrite":
                sandbox["writableRoots"] = params["runtimeWorkspaceRoots"][1:]
            active = bool(turns) and turns[-1]["status"] == "inProgress"
            if active:
                assert params["sandbox"] == "read-only"
                # A cached declaration cannot authorize a call before resume is confirmed.
                invoke(thread, turns[-1]["id"],"create_file",dict(path="denied.txt",content="denied"),
                       call="before-resume",success=False)
                assert not (root / "project/denied.txt").exists()
            result = {"thread": {"id": thread, "turns": turns, "status": {"type": "active" if active else "idle"}}, "model": params["model"],
                      "cwd": params["cwd"], "sandbox": sandbox, "approvalPolicy": params["approvalPolicy"],
                      "approvalsReviewer": params["approvalsReviewer"]}
            if method == "thread/resume":
                if recovery:
                    assert turns[-1]["status"] == "failed" and turns[-1]["error"]["message"]=="fixture-native-failed"
                    status = "active" if recovery=="active" else "systemError"
                    result["thread"]["status"] = dict(type=status,activeFlags=[])
                    trace("resume-status",thread=thread,status=status,terminal=turns[-1]["status"])
                native_history.resume(params, result["thread"])
        elif method in PAGES:
            thread = params["threadId"]
            result, finished = native_history.page(method, params)
            turns = native_history.turns[thread]
        elif method == "thread/unsubscribe":
            trace(method, thread=params["threadId"])
            result = {"status": "unsubscribed"}
        print(json.dumps({"id": req["id"], "result": result}), flush=True)
        if method in PAGES and finished and turns and turns[-1]["status"] == "inProgress":
            assert phase == "resume"
            # The adapter publishes the active binding only after its post-page
            # queue check. Keep serving stdio until that check is answered.
            awaiting_reconciliation.add(thread)
        elif method == "thread/queue/list" and params["threadId"] in awaiting_reconciliation:
            thread = params["threadId"]
            awaiting_reconciliation.remove(thread)
            turns = native_history.turns[thread]
            verify_ticket(root, catalogs[thread], thread, turns[-1]["id"])
            turns[-1]["status"] = "interrupted"
            save(root / (thread + ".json"), turns)
            notify("turn/completed", threadId=thread, turn=turns[-1])
        elif method == "thread/settings/update":
            settings = {key: params[key] for key in ("approvalPolicy", "approvalsReviewer", "sandboxPolicy", "cwd")}
            notify("thread/settings/updated", threadId=params["threadId"], threadSettings=settings)
        elif method == "turn/start":
            thread, prompt, model = params["threadId"], params["input"][0]["text"], params["model"]
            turn = result["turn"]["id"]
            trace(method, thread=thread, prompt=prompt, model=model,
                  mode_model=params.get("collaborationMode", {}).get("settings", {}).get("model"))
            live = host_state(root / "profile", "budget/sessions.json")["agents"]
            bound, = [r for r in live.values() if r.get("thread") == thread]
            window = 1048576 if prompt in ("child-first", "child-resumed") or (
                recovery and recovery!="same" and prompt!="first request") else 98304
            assert not bound.get("modelRouteError") and bound["budgetPolicy"] == dict(
                window=window,reserve=4096,margin=8), (prompt,bound.get("budgetPolicy"))
            notify("turn/started", threadId=thread, turn=result["turn"])
            definitions = catalogs[thread]
            if recovery:
                # Route a real request through the deployed relay before reporting
                # the native outcome. Keep the failed turn in the authoritative store.
                response = request(endpoint, model, thread, prompt, [])
                snapshot = root/(thread+".json")
                items = [dict(type="userMessage",id="user-"+turn,content=[dict(type="text",text=prompt)])]
                if prompt=="first request":
                    finished = dict(result["turn"],status="failed",items=items,
                                    error=dict(message="fixture-native-failed",codexErrorInfo=None,additionalDetails=None))
                else:
                    reply = response["output"][0]["content"][0]["text"]
                    items.append(dict(type="agentMessage",id="answer-"+turn,text=reply))
                    finished = dict(result["turn"],status="completed",items=items)
                for item in items:
                    notify("item/completed",threadId=thread,turnId=turn,item=item)
                save(snapshot,[*json.loads(snapshot.read_bytes()),finished])
                notify("turn/completed",threadId=thread,turn=finished)
                continue
            verify_project_edits(root, prompt, params, turn, definitions, notify)
            assert EDIT_TOOLS | {"ticket_create_file"} <= definitions.keys()
            tools = [{"type":"function", "name":name, "parameters":d["inputSchema"]}
                     for name,d in definitions.items() if name in EDIT_TOOLS | {
                         "ticket_create_file", "collaboration_inbox", "collaboration_request"}]
            response = request(endpoint, model, thread, prompt, tools)
            first, = response["output"]
            if first["type"] == "function_call":
                assert first["name"] == "collaboration_inbox"
                call_id = first["call_id"]
                output = invoke(thread,turn,"collaboration_inbox",json.loads(first["arguments"]),call=call_id)
                inbox = json.loads(output)
                assert inbox["self"] == routes[thread] and not inbox["requests"]
                trace("item/tool/call", thread=thread, prompt=prompt, call_id=call_id, owner=inbox["self"])
                history = [{"role": "user", "content": prompt}, first,
                           {"type": "function_call_output", "call_id": call_id, "output": output}]
                response = request(endpoint, model, thread, history, tools)
            reply = response["output"][0]["content"][0]["text"]
            items = [{"type": "userMessage", "id": "user-" + turn, "content": [{"type": "text", "text": prompt}]},
                     {"type": "agentMessage", "id": "answer-" + turn, "text": reply}]
            for item in items:
                notify("item/completed", threadId=thread, turnId=turn, item=item)
            snapshot = root / (thread + ".json")
            finished = dict(result["turn"], status="completed", items=items)
            save(snapshot, [*json.loads(snapshot.read_bytes()), finished])
            notify("turn/completed", threadId=thread, turn=finished)


def exercise(agent, driver, host, root, servers, recovery=None):
    profile, project = root / "profile", root / "project"
    profile.mkdir()
    project.mkdir()
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module", ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    (plugins / "Logic/View").mkdir()
    shutil.copy2(driver, plugins / "Logic/View")
    save(profile / "projects.json", {"version": 1, "activeProject": "p", "executionMode": "serial", "projects": [
        {"id": "p", "name": "Session route fixture", "path": project.as_posix()}]})
    env = dict(os.environ, AGENTAPP_QWEN_BASE_URL="http://127.0.0.1:1/v1", AGENTAPP_QWEN_MODEL="untrusted-override")
    for key in ("PYTHONPATH", "AGENTAPP_RELAY_API_KEY", "AGENT_PROTOCOL_PROVIDER",
                "AGENTAPP_RELAY_AUTH_MODE", "AGENTAPP_RELAY_CONTEXT_WINDOW"):
        env.pop(key, None)
    profiles = []
    def model_output(server, body):
        names = {t["name"] for t in body["tools"]}
        prompt = next(item["content"] for item in body["input"] if item.get("role") == "user" and
                      isinstance(item.get("content"), str) and item["content"].startswith(("main-", "child-")))
        assert (names & EDIT_TOOLS) == (set() if prompt.startswith("main-") else EDIT_TOOLS), names
        assert "ticket_create_file" not in names, names
        if body.get("tool_choice") == "required":
            tool, = [t for t in body["tools"] if t["name"] == "collaboration_inbox"]
            return [{"type": "function_call", "name": tool["name"], "call_id": uuid.uuid4().hex, "arguments": "{}"}]
        return [{"type": "message", "role": "assistant", "status": "completed",
                 "content": [{"type": "output_text", "text": server.reply_text}]}]

    for label, server in zip(("a", "b"), servers):
        key_var = "AGENT_FIXTURE_SESSION_KEY_" + label.upper()
        env[key_var] = uuid.uuid4().hex
        server.input_tokens = 71 if label == "a" else 200000
        server.expected_authorization = ["Bearer " + env[key_var]]
        server.prefix, server.receipts, server.reply_text = "/" + label + "/v1", [], "answer from " + label.upper()
        server.response_output = None if recovery else lambda body, current=server: model_output(current, body)
        profiles.append({"id": "service-" + label, "name": "Service " + label, "model": SHARED_MODEL,
                         "baseUrl": f"http://127.0.0.1:{server.server_port}{server.prefix}",
                         "contextWindow": 98304 if label == "a" else 1048576})
    save(profile / "model-services.json", {"version": 2, "defaultId": "service-a", "profiles": profiles})
    ports = [s.server_port for s in servers]
    assert not {8081, 8082}.intersection(ports)
    (root / "sitecustomize.py").write_text(f'''import sys
from pathlib import Path
def check(event, args):
    if event == "socket.connect":
        host, port = args[1][:2]
    elif event == "socket.getaddrinfo":
        host, port = args[:2]
    else:
        return
    if host != "127.0.0.1" or port not in {ports!r}:
        Path(__file__).with_name("blocked-upstream").touch()
        raise ConnectionRefusedError("Only temporary fixture upstreams are available")
if Path(sys.argv[0]).name == "budget_guard.py":
    sys.addaudithook(check)
    Path(__file__).with_name("guard-audited").touch()
''', encoding="utf-8")
    env.update(AGENTAPP_DATA_DIR=str(profile), AGENTAPP_CODEX_EXE=str(host), AGENTAPP_PYTHON=sys.executable,
               AGENT_PROTOCOL_PYTHON=sys.executable, AGENT_PROTOCOL_SCRIPT=str(Path(__file__).resolve()),
               AGENT_PROTOCOL_DIR=str(root), AGENT_ROUTE_UPSTREAM_PORTS=json.dumps(ports),
               QT_QPA_PLATFORM="offscreen", AGENT_TEST_RELAY_HOOK=str(root / "sitecustomize.py"), PYTHONDONTWRITEBYTECODE="1")
    exits = {}
    if recovery:
        env["AGENT_ROUTE_FAILURE"] = recovery
    for phase in (("first","resume") if not recovery or recovery=="restart" else ("first",)):
        child = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                               env={**env, "AGENT_SESSION_ROUTE_PHASE": phase}, capture_output=True, timeout=48)
        log = child.stdout + child.stderr
        assert all(env["AGENT_FIXTURE_SESSION_KEY_" + key].encode() not in log for key in ("A", "B")), "Fixture credential leaked in desktop log"
        (root / (phase + ".log")).write_bytes(log)
        exits[phase] = child.returncode
        save(root / "phase-exits.json", exits)
        save(root / "receipts.json", {s.prefix: s.receipts for s in servers})
        if child.returncode or b"Verified session routing transcript" not in log:
            failure = root / "native-error.log"
            trace = failure.read_bytes() if failure.exists() else b""
            for key in ("A", "B"):
                trace = trace.replace(env["AGENT_FIXTURE_SESSION_KEY_" + key].encode(), b"[redacted]")
            raise AssertionError((phase, child.returncode, root, (log + trace)[-3500:].decode(errors="replace")))

        if phase == "first" and not recovery:
            states = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]
            windows = {row["modelProfileId"]: row["usage"] for row in states.values() if row.get("usage")}
            policies = {row["modelProfileId"]: row["budgetPolicy"] for row in states.values() if row.get("usage")}
            for model, window in (("service-a",98304),("service-b",1048576)):
                assert policies[model] == dict(window=window,reserve=4096,margin=8), (model,policies)
            assert windows["service-a"]["effectiveWindow"] == 98304
            assert windows["service-b"]["effectiveWindow"] == 1048576 and windows["service-b"]["input"] == 200000
            env["AGENT_ROUTE_TURN"] = seed_running_ticket(root, profile)

    assert not list((profile / "agent-history").glob("*")), "Native history was duplicated on disk"
    assert (root / "guard-audited").exists() and not (root / "blocked-upstream").exists(), root
    rows = [json.loads(line) for line in (root / "native.jsonl").read_bytes().splitlines()]
    turns = [r for r in rows if r["method"] == "turn/start"]
    if recovery:
        prompts = ["first request"] if recovery=="active" else ["first request","请说明上一轮失败的原因"]
        assert [r["prompt"] for r in turns]==prompts and len({r["thread"] for r in turns})==1, rows
        status = [r for r in rows if r["method"]=="resume-status"]
        if recovery=="same":
            assert not status, status
        else:
            assert status and all(r["terminal"]=="failed" and r["status"]==(
                "active" if recovery=="active" else "systemError") for r in status), rows
            if recovery=="restart":
                assert turns[-1]["phase"]=="resume" and all(r["phase"]=="resume" for r in status),rows
        audit = [json.loads(line) for line in (root/"peer-queue.jsonl").read_bytes().splitlines()]
        added, started, deleted = [[r["id"] for r in audit if r["method"]=="thread/queue/"+op]
                                   for op in ("add","start","delete")]
        assert len(set(added))==len(added)==2 and started==added[:len(prompts)] and deleted==added[len(prompts):],audit
        assert all(r["thread"]==turns[0]["thread"] for r in audit),audit
        assert json.loads((root/"peer-queue.json").read_bytes())=={}
        expected = [prompts,[]] if recovery in ("same","active") else [prompts[:1],prompts[1:]]
        for server, sent in zip(servers, expected):
            calls = [r for r in server.receipts if r["path"]==server.prefix+"/responses"]
            assert len(calls)==len(sent) and all(r["auth_matches"] for r in server.receipts),server.receipts
            for receipt,prompt in zip(calls,sent):
                assert prompt in str(receipt["input"]),receipt
        print("C1",recovery,"native starts",len(turns),"provider calls",[len(p) for p in expected],flush=True)
        return
    assert [r["prompt"] for r in turns] == ["main-first", "child-first", "main-again", "child-resumed", "child-default"], turns
    assert all(r["model"] == SHARED_MODEL and r["mode_model"] in (None, SHARED_MODEL) for r in turns)
    main, component = turns[0]["thread"], turns[1]["thread"]
    operations = [json.loads(row) for row in (root / "peer-queue.jsonl").read_bytes().splitlines()]
    added, started = [[(r["thread"], r["id"]) for r in operations if r["method"] == "thread/queue/" + op]
                      for op in ("add", "start")]
    assert added == started and len(set(started)) == 5 and [t for t, _ in started] == [r["thread"] for r in turns]
    assert json.loads((root / "peer-queue.json").read_bytes()) == {}
    assert main != component and [r["thread"] for r in turns] == [main, component, main, component, component], turns
    started = [r for r in rows if r["method"] == "thread/start"]
    assert [(r["phase"], r["thread"], r["window"]) for r in started] == [
        ("first", main, 98304), ("first", component, 1048576)], started
    assert all(r["model"] == SHARED_MODEL for r in started)
    resumed = next(i for i, r in enumerate(rows) if r["phase"] == "resume" and r["method"] == "thread/resume" and r["thread"] == component)
    assert rows[resumed]["model"] == SHARED_MODEL and rows[resumed]["window"] == 1048576, rows[resumed]
    assert resumed < rows.index(turns[3])
    switched = [r for r in rows[rows.index(turns[3]) + 1:rows.index(turns[4])] if r.get("thread") == component]
    assert [r["method"] for r in switched] == ["thread/unsubscribe", "thread/resume"], switched
    assert switched[-1]["model"] == SHARED_MODEL and switched[-1]["window"] == 98304, switched
    calls = [row for row in rows if row["method"] == "item/tool/call"]
    assert [(r["thread"], r["prompt"]) for r in calls] == [(main, "main-first"), (main, "main-again")], calls
    agents = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]
    stale, = [r for r in agents.values() if r.get("thread")==main]
    active, = [r for r in agents.values() if r.get("thread")==component]
    assert stale["modelProfileId"]=="service-a" and stale.get("modelRouteError") and "modelRoute" not in stale
    assert "budgetPolicy" not in stale, stale.get("budgetPolicy")
    assert not active.get("modelRouteError") and active["budgetPolicy"] == dict(window=98304,reserve=4096,margin=8)
    assert all(r["thread"]!=main for r in turns[3:]), "Inactive binding issued a new turn"
    assert [(agents[r["actor"]]["thread"], agents[r["actor"]]["target"]) for r in started] == [(main, 0), (component, 0)]
    for server, prompts in zip(servers, (("main-first", "main-first", "main-again", "main-again", "child-default"),
                                         ("child-first", "child-resumed"))):
        assert len(server.receipts) == 2 * len(prompts), (server.prefix, [r["path"] for r in server.receipts])
        for i, prompt in enumerate(prompts):
            counted, response = server.receipts[2*i:2*i+2]
            assert counted["path"] == server.prefix + "/responses/input_tokens" and response["path"] == server.prefix + "/responses"
            for receipt in (counted, response):
                assert receipt["model"] == SHARED_MODEL and receipt["auth_matches"] and receipt["authorization_count"] == 1
                assert {"role": "user", "content": prompt} in receipt["input"], receipt
    replies = [item for receipt in servers[0].receipts if receipt["path"] == servers[0].prefix + "/responses"
               for item in receipt["input"] if item.get("type") == "function_call_output"]
    assert [(r["call_id"], json.loads(r["output"])["self"]) for r in replies] == [
        (r["call_id"], r["owner"]) for r in calls], replies


if __name__ == "__main__":
    if len(sys.argv) == 1:
        root = Path(os.environ["AGENT_PROTOCOL_DIR"])
        try:
            native(root)
        except Exception:
            (root / "native-error.log").write_text(traceback.format_exc(), encoding="utf-8")
            raise
    else:
        agent, driver, host, scratch = (Path(arg).resolve() for arg in sys.argv[1:5])
        recovery = sys.argv[5] if len(sys.argv)>5 else None
        assert recovery in (None,"same","switch","restart","active")
        scratch.mkdir(parents=True, exist_ok=True)
        root = Path(tempfile.mkdtemp(prefix="session-route-", dir=scratch))
        print("Session routing fixture:", root, flush=True)
        with ThreadingHTTPServer(("127.0.0.1", 0), Backend) as a, ThreadingHTTPServer(("127.0.0.1", 0), Backend) as b:
            for server in (a, b):
                threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                exercise(agent, driver, host, root, (a, b),recovery)
            finally:
                a.shutdown()
                b.shutdown()
