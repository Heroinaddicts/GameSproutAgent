"""Send normal desktop chats through the native protocol and the deployed, thread-bound relay."""
import hashlib
import json
import os
from http.client import HTTPConnection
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

from CheckModelSettingsRelay import Backend, SHARED_MODEL, request


def save(path, value):
    path.write_text(json.dumps(value, indent=2), encoding="utf-8")


def mcp(config, method, params, unavailable=False):
    url = urlsplit(config["url"])
    assert url.scheme == "http" and url.hostname == "127.0.0.1" and url.port not in (None, 8081, 8082)
    connection = HTTPConnection(url.hostname, url.port, timeout=8)
    try:
        body = {"jsonrpc": "2.0", "id": 1, "method": method, "params": params}
        connection.request("POST", url.path, json.dumps(body), {**config["http_headers"], "Content-Type": "application/json"})
        response = json.load(connection.getresponse())
        if unavailable:
            assert response["error"]["code"] == -32602, response
            return
        return response["result"]
    finally:
        connection.close()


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
                             "title": "Route test", "acceptance": "Check tools", "events": events})
    turn = uuid.uuid4().hex
    binding = dict(owner=owner, turn=turn, number=1, revision=2, kind="execute")
    save(profile / "collaboration-dispatch.json", {"version": 1, "turns": [dict(binding, unfinished=True)],
         "jobs": [dict(binding, phase="running", title="Route test", userStoppedTurn=turn)]})
    snapshot = root / (worker["threadId"] + ".json")
    save(snapshot, [*json.loads(snapshot.read_bytes()), {"id": turn, "status": "inProgress", "items": []}])


def live_menu(config, *, ticket):
    # Stdio turn events and MCP discovery travel on different transports. A
    # pre-turn component catalog contains both families until the event lands.
    inactive = "read_file" if ticket else "ticket_create_file"
    deadline = time.monotonic() + 3
    while True:
        tools = mcp(config, "tools/list", {})["tools"]
        if all(d["name"] != inactive for d in tools):
            return tools
        assert time.monotonic() < deadline, [t["name"] for t in tools]
        time.sleep(0.01)


def verify_ticket(root, config, thread, turn):
    listed = {t["name"] for t in live_menu(config, ticket=True)}
    assert "ticket_create_file" in listed and EDIT_TOOLS.isdisjoint(listed), listed
    meta = {"threadId": thread, "x-codex-turn-metadata": {"turn_id": turn}}
    for name in EDIT_TOOLS:
        mcp(config, "tools/call", {"name": name, "arguments": {"path": "denied.txt", "content": "denied"},
            "_meta": {**meta, "callId": "deny-" + name}}, unavailable=True)
    assert not (root / "project/denied.txt").exists()
    for label, extra in (("bad-field", {}), ("stale", {"revision": 1})):
        result = mcp(config, "tools/call", {"name": "collaboration_request", "_meta": {**meta, "callId": label},
                     "arguments": {"action": "deliver", "delivery_version": 1, **extra}})
        assert result["isError"] and "delivery_version" in result["content"][0]["text"], result


def verify_project_edits(root, config, prompt, params, turn, definitions, notify):
    coordinator = prompt.startswith("main-")
    listed = {d["name"]: d for d in definitions}
    instructions = params["collaborationMode"]["settings"]["developer_instructions"]
    path = "protocol-edit-" + prompt + ".txt"
    file = root / "project" / path

    def call(name, arguments, *, success=True, unavailable=False, turn_id=turn):
        result = mcp(config, "tools/call", {"name": name, "arguments": arguments, "_meta": {
            "threadId": params["threadId"], "callId": uuid.uuid4().hex,
            "x-codex-turn-metadata": {"turn_id": turn_id}}}, unavailable=unavailable)
        if not unavailable:
            assert result["isError"] is not success, result
            return result["content"][0]["text"]

    create = {"path": path, "content": "version one\n"}
    if coordinator:
        assert params["sandboxPolicy"]["type"] == "readOnly"
        assert EDIT_TOOLS.isdisjoint(listed) and all(name not in instructions for name in EDIT_TOOLS)
        call("create_file", create, unavailable=True)
        call("edit_file", {"path": path}, unavailable=True)
        assert not file.exists()
        return
    assert params["sandboxPolicy"]["type"] == "workspaceWrite"
    assert all(not listed[name]["annotations"]["readOnlyHint"] and name in instructions for name in EDIT_TOOLS)
    assert "expected_version" in listed["edit_file"]["inputSchema"]["required"]
    call("create_file", create, success=False, turn_id="other-turn")
    call("create_file", {**create, "root": "unassigned"}, success=False)
    assert not file.exists()
    call("create_file", {**create, "root": "."})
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
    # The settings notification travels over stdio, independently of the MCP socket.
    deadline = time.monotonic() + 3
    while not EDIT_TOOLS.isdisjoint(t["name"] for t in mcp(config, "tools/list", {})["tools"]):
        assert time.monotonic() < deadline, "Unconfirmed edit permission remained published"
        time.sleep(0.01)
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
    routes = {}
    catalogs = {}

    def trace(method, **fields):
        with (root / "native.jsonl").open("a", encoding="utf-8") as log:
            print(json.dumps({"phase": phase, "method": method, **fields}), file=log)

    def notify(method, **params):
        print(json.dumps({"method": method, "params": params}), flush=True)

    for line in sys.stdin.buffer:
        req = json.loads(line)
        if "id" not in req or "method" not in req:
            continue
        method, params = req["method"], req.get("params", {})
        result = {}
        if method == "environment/info":
            result = {"shell": {"name": "sh", "path": "/fixture/sh"}, "cwd": root.as_uri()}
        elif method == "config/read":
            result = {"config": {}, "origins": {}}
        elif method in ("thread/start", "thread/resume"):
            native = params["config"]
            window = native["model_context_window"]
            assert native["model_auto_compact_token_limit"] == window * 9 // 10
            if window == 1048576:
                path = Path(native["model_catalog_json"])
                assert path.is_file() and path.parent == root / "profile"
                model, = json.loads(path.read_bytes())["models"]
                assert model["slug"] == model["display_name"] == params["model"] == SHARED_MODEL
                assert model["context_window"] == model["max_context_window"] == window
                assert model["effective_context_window_percent"] == 95
                assert model["base_instructions"] == model["model_messages"]["instructions_template"]
                assert not {"api_key", "base_url", "http_headers"}.intersection(model)
            else:
                assert window == 98304 and "model_catalog_json" not in native
            config = params["config"]["mcp_servers.gamesprout_project"]
            actor = config["http_headers"]["X-GameSprout-Session"]
            if method == "thread/start":
                thread = uuid.uuid4().hex
                save(root / (thread + ".json"), [])
            else:
                thread = params["threadId"]
            turns = json.loads((root / (thread + ".json")).read_bytes())
            routes[thread] = config
            # Native Codex keeps the connection's discovery result across turn boundaries.
            catalogs[thread] = mcp(config, "tools/list", {})["tools"]
            trace(method, actor=actor, thread=thread, model=params["model"], window=params["config"].get("model_context_window"))
            box = {"read-only": "readOnly", "workspace-write": "workspaceWrite", "danger-full-access": "dangerFullAccess"}
            sandbox = {"type": box[params["sandbox"]]}
            if sandbox["type"] != "dangerFullAccess":
                sandbox["networkAccess"] = False
            if sandbox["type"] == "workspaceWrite":
                sandbox["writableRoots"] = params["runtimeWorkspaceRoots"][1:]
            active = bool(turns) and turns[-1]["status"] == "inProgress"
            if active:
                # A cached declaration cannot authorize a call before resume is confirmed.
                denied = mcp(config, "tools/call", {"name": "create_file",
                    "arguments": {"path": "denied.txt", "content": "denied"},
                    "_meta": {"threadId": thread, "callId": "before-resume",
                              "x-codex-turn-metadata": {"turn_id": turns[-1]["id"]}}})
                assert denied["isError"] and not (root / "project/denied.txt").exists(), denied
            result = {"thread": {"id": thread, "turns": turns, "status": {"type": "active" if active else "idle"}}, "model": params["model"],
                      "cwd": params["cwd"], "sandbox": sandbox, "approvalPolicy": params["approvalPolicy"],
                      "approvalsReviewer": params["approvalsReviewer"]}
        elif method == "thread/unsubscribe":
            trace(method, thread=params["threadId"])
            result = {"status": "unsubscribed"}
        print(json.dumps({"id": req["id"], "result": result}), flush=True)
        if method == "thread/resume" and active:
            assert phase == "resume" and params["sandbox"] == "read-only"
            verify_ticket(root, config, thread, turns[-1]["id"])
            turns[-1]["status"] = "interrupted"
            save(root / (thread + ".json"), turns)
            notify("turn/completed", threadId=thread, turn=turns[-1])
        elif method == "thread/settings/update":
            settings = {key: params[key] for key in ("approvalPolicy", "approvalsReviewer", "sandboxPolicy", "cwd")}
            notify("thread/settings/updated", threadId=params["threadId"], threadSettings=settings)
        elif method == "turn/start":
            thread, prompt, model = params["threadId"], params["input"][0]["text"], params["model"]
            turn = uuid.uuid4().hex
            trace(method, thread=thread, prompt=prompt, model=model,
                  mode_model=params.get("collaborationMode", {}).get("settings", {}).get("model"))
            notify("turn/started", threadId=thread, turn={"id": turn, "status": "inProgress"})
            config = routes[thread]
            definitions = live_menu(config, ticket=False)
            verify_project_edits(root, config, prompt, params, turn, definitions, notify)
            cached = {d["name"] for d in catalogs[thread]}
            if prompt.startswith("main-"):
                assert EDIT_TOOLS.isdisjoint(cached)
            else:
                assert EDIT_TOOLS | {"ticket_create_file"} <= cached, cached
            prefix = "mcp__gamesprout_project__"
            tools = [{"type": "function", "name": prefix + d["name"], "parameters": d["inputSchema"]}
                     for d in catalogs[thread] if d["name"] in EDIT_TOOLS | {
                         "ticket_create_file", "collaboration_inbox", "collaboration_request"}]
            response = request(endpoint, model, thread, prompt, tools)
            first, = response["output"]
            if first["type"] == "function_call":
                assert first["name"] == prefix + "collaboration_inbox"
                call_id = first["call_id"]
                result = mcp(config, "tools/call", {"name": "collaboration_inbox", "arguments": json.loads(first["arguments"]),
                             "_meta": {"threadId": thread, "callId": call_id, "x-codex-turn-metadata": {"turn_id": turn}}})
                assert not result["isError"], result
                output = result["content"][0]["text"]
                inbox = json.loads(output)
                assert inbox["self"] == config["http_headers"]["X-GameSprout-Session"] and not inbox["requests"]
                trace("tools/call", thread=thread, prompt=prompt, call_id=call_id, owner=inbox["self"])
                history = [{"role": "user", "content": prompt}, first,
                           {"type": "function_call_output", "call_id": call_id, "output": output}]
                response = request(endpoint, model, thread, history, tools)
            reply = response["output"][0]["content"][0]["text"]
            items = [{"type": "userMessage", "id": "user-" + turn, "content": [{"type": "text", "text": prompt}]},
                     {"type": "agentMessage", "id": "answer-" + turn, "text": reply}]
            for item in items:
                notify("item/completed", threadId=thread, turnId=turn, item=item)
            snapshot = root / (thread + ".json")
            finished = {"id": turn, "status": "completed", "items": items}
            save(snapshot, [*json.loads(snapshot.read_bytes()), finished])
            notify("turn/completed", threadId=thread, turn=finished)


def exercise(agent, driver, host, root, servers):
    profile, project, plugins = root / "profile", root / "project", root / "plugins"
    profile.mkdir()
    project.mkdir()
    shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module", ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    (plugins / "Logic/View").mkdir()
    shutil.copy2(driver, plugins / "Logic/View")
    save(profile / "projects.json", {"version": 1, "activeProject": "p", "projects": [
        {"id": "p", "name": "Session route fixture", "path": project.as_posix(), "collaborationMode": "serial"}]})
    env = dict(os.environ)
    for key in ("AGENTAPP_QWEN_BASE_URL", "AGENTAPP_QWEN_MODEL", "AGENTAPP_RELAY_API_KEY", "AGENT_PROTOCOL_PROVIDER",
                "AGENTAPP_RELAY_AUTH_MODE", "AGENTAPP_RELAY_CONTEXT_WINDOW"):
        env.pop(key, None)
    profiles = []
    def model_output(server, body):
        names = {t["name"].removeprefix("mcp__gamesprout_project__") for t in body["tools"]}
        prompt = next(item["content"] for item in body["input"] if item.get("role") == "user" and
                      isinstance(item.get("content"), str) and item["content"].startswith(("main-", "child-")))
        assert (names & EDIT_TOOLS) == (set() if prompt.startswith("main-") else EDIT_TOOLS), names
        assert "ticket_create_file" not in names, names
        if body.get("tool_choice") == "required":
            tool, = [t for t in body["tools"] if t["name"].endswith("__collaboration_inbox")]
            return [{"type": "function_call", "name": tool["name"], "call_id": uuid.uuid4().hex, "arguments": "{}"}]
        return [{"type": "message", "role": "assistant", "status": "completed",
                 "content": [{"type": "output_text", "text": server.reply_text}]}]

    for label, server in zip(("a", "b"), servers):
        key_var = "AGENT_FIXTURE_SESSION_KEY_" + label.upper()
        env[key_var] = uuid.uuid4().hex
        server.input_tokens = 71 if label == "a" else 200000
        server.expected_authorization = ["Bearer " + env[key_var]]
        server.prefix, server.receipts, server.reply_text = "/" + label + "/v1", [], "answer from " + label.upper()
        server.response_output = lambda body, current=server: model_output(current, body)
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
               QT_QPA_PLATFORM="offscreen", PYTHONPATH=str(root), PYTHONDONTWRITEBYTECODE="1")
    exits = {}
    for phase in ("first", "resume"):
        child = subprocess.run([str(agent), f"--plugin-dir={plugins}"], cwd=root,
                               env={**env, "AGENT_SESSION_ROUTE_PHASE": phase}, capture_output=True, timeout=48)
        log = child.stdout + child.stderr
        assert all(env["AGENT_FIXTURE_SESSION_KEY_" + key].encode() not in log for key in ("A", "B")), "Fixture credential leaked in desktop log"
        (root / (phase + ".log")).write_bytes(log)
        exits[phase] = child.returncode
        save(root / "phase-exits.json", exits)
        save(root / "receipts.json", {s.prefix: s.receipts for s in servers})
        assert child.returncode == 0 and b"Verified session routing transcript" in log, (phase, child.returncode, root)

        if phase == "first":
            states = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]
            windows = {row["modelProfileId"]: row["usage"] for row in states.values() if row.get("usage")}
            assert windows["service-a"]["effectiveWindow"] == 98304
            assert windows["service-b"]["effectiveWindow"] == 1048576 and windows["service-b"]["input"] == 200000
            seed_running_ticket(root, profile)

    attempts = [(e["item"], e["kind"], e["ticket"], e["outcome"], e.get("toolTarget", {}).get("number"))
                for path in (profile / "agent-history").glob("*.json") for e in json.loads(path.read_bytes())["events"]
                if e.get("action") == "deliver" and e["kind"] in ("tool-start", "tool-result")]
    assert attempts == [("bad-field", "tool-start", 1, "", 1), ("bad-field", "tool-result", 1, "error", None),
                        ("stale", "tool-start", 0, "", None), ("stale", "tool-result", 0, "error", None)], attempts
    assert (root / "guard-audited").exists() and not (root / "blocked-upstream").exists(), root
    rows = [json.loads(line) for line in (root / "native.jsonl").read_bytes().splitlines()]
    turns = [r for r in rows if r["method"] == "turn/start"]
    assert [r["prompt"] for r in turns] == ["main-first", "child-first", "main-again", "child-resumed", "child-default"], turns
    assert all(r["model"] == SHARED_MODEL and r["mode_model"] in (None, SHARED_MODEL) for r in turns)
    main, component = turns[0]["thread"], turns[1]["thread"]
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
    calls = [row for row in rows if row["method"] == "tools/call"]
    assert [(r["thread"], r["prompt"]) for r in calls] == [(main, "main-first"), (main, "main-again")], calls
    agents = json.loads((profile / "budget/sessions.json").read_bytes())["agents"]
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
        agent, driver, host, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
        scratch.mkdir(parents=True, exist_ok=True)
        root = Path(tempfile.mkdtemp(prefix="session-route-", dir=scratch))
        print("Session routing fixture:", root, flush=True)
        with ThreadingHTTPServer(("127.0.0.1", 0), Backend) as a, ThreadingHTTPServer(("127.0.0.1", 0), Backend) as b:
            for server in (a, b):
                threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                exercise(agent, driver, host, root, (a, b))
            finally:
                a.shutdown()
                b.shutdown()
