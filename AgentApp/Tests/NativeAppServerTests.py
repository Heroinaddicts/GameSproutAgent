"""Exercise the bundled App Server over stdio, with an isolated loopback Responses service."""
import argparse
from contextlib import ExitStack, contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import subprocess
import tempfile
import threading
import time

from NativeCollaboration import Exchange, check_projection, delivery, messages, output_text


MODEL = "gpt-5.5"
PARENT = "isolated-parent-input"
CHILD = "isolated-child-task"
PARENT_REPLY = "parent-finished"
CHILD_REPLY = "child-finished"
INSPECT = "call-inspect"
CHILD_INSPECT = "call-child"
PERMISSIONS = "call-permissions"
SPAWN = "call-spawn"
WAIT = "call-wait"
ARGUMENTS = {"path": "missing.txt"}
CHILD_ARGUMENTS = {"path": "sample.txt"}
SAMPLE = "child-inspected-file"
PLAN_INPUT = "planning-control-input"
PLAN_TEXT = "# Local review\n- Read the fixture\n- Report the result\n"
ACTIVE = "active-control-input"
STEER = "additional-control-input"
REMOVED = "withdrawn-control-input"
QUEUED = "deferred-control-input"
PROBE = "call-control-preview"
TERMINAL_INPUT = "isolated-background-terminals"
PROFILE_INPUT = "isolated-permission-profile"
SLEEP = "Start-Sleep -Seconds 30" if os.name == "nt" else "/bin/sleep 30"
TERMINAL_CALLS = ("call-sleep-first", "call-sleep-second")
TOOL = {"type": "function", "name": "fixture_probe", "description": "Inspect a local test fixture",
        "inputSchema": {"type": "object", "properties": {"path": {"type": "string"}},
                        "required": ["path"], "additionalProperties": False}}


def encode(value):
    return json.dumps(value, separators=(",", ":")).encode()


def call(identity, name, arguments, **extra):
    return {"type": "function_call", "call_id": identity, "name": name,
            "arguments": encode(arguments).decode(), **extra}


def answer(text):
    return {"type": "message", "id": "msg_" + text, "role": "assistant", "status": "completed",
            "content": [{"type": "output_text", "text": text}]}


class Responses(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, data, content_type):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        try:
            assert self.headers.get("Authorization") == "Bearer test-only"
            if self.path == "/v1/responses/input_tokens":
                return self.reply(encode({"input_tokens": 300}), "application/json")
            assert self.path == "/v1/responses", self.path
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            exchange = getattr(self.server, "exchange", None)
            assert body["model"] == (exchange.model if exchange else MODEL) and body["stream"]
            with self.server.lock:
                step, item = exchange.reply(body) if exchange else self.next_item(body)
                assert step not in self.server.steps, f"duplicate model step {step}"
                self.server.steps.append(step)
            if exchange:
                exchange.before_response(step)
            if step == "controls-active":
                # Keep the actual turn busy until the client has edited the native queue.
                self.server.received.set()
                assert self.server.respond.wait(25), "active response was never released"
            if step.startswith("stop-active-"):
                self.server.received.set()
                assert self.server.respond.wait(25), "interrupted request was never released"
                return
            identity = "response-" + step
            events = [
                {"type": "response.created", "response": {"id": identity}},
                {"type": "response.output_item.done", "output_index": 0, "item": item},
                {"type": "response.completed", "response": {
                    "id": identity, "status": "completed", "output": [item],
                    "usage": {"input_tokens": 300, "output_tokens": 12, "total_tokens": 312}}},
            ]
            if step == "controls-plan":
                # Send only assistant text. The native parser owns plan items and deltas.
                empty = dict(item, status="in_progress", content=[{"type": "output_text", "text": ""}])
                events[1:1] = [
                    {"type": "response.output_item.added", "output_index": 0, "item": empty},
                    {"type": "response.output_text.delta", "output_index": 0, "item_id": item["id"],
                     "content_index": 0, "delta": item["content"][0]["text"]},
                ]
            self.reply(b"".join(b"data: " + encode(event) + b"\n\n" for event in events), "text/event-stream")
        except Exception as error:
            self.server.errors.put(error)
            self.send_error(400)

    @staticmethod
    def next_item(body):
        inputs = body["input"]
        users = messages(inputs, "user")
        if users and users[-1].startswith(("stop-active-", "stop-retained-", "stop-fresh-", "stop-after-resume-")):
            return users[-1], answer("answered-" + users[-1])
        outputs = {}
        for item in inputs:
            if item.get("type") == "function_call_output":
                key = item["call_id"]
                assert key not in outputs, "duplicated tool output"
                outputs[key] = output_text(item["output"])
        if PROFILE_INPUT in users:
            assert not outputs
            return "profile-selection", answer("profile-reply")
        if TERMINAL_INPUT in users:
            assert {"exec_command", "write_stdin"} <= {t.get("name") for t in body["tools"]}
            assert list(outputs) == list(TERMINAL_CALLS[:len(outputs)])
            if len(outputs) == len(TERMINAL_CALLS):
                return "terminals-running", answer("terminal-reply")
            identity = TERMINAL_CALLS[len(outputs)]
            return identity, call(identity, "exec_command", {"cmd": SLEEP, "login": False, "yield_time_ms": 250})
        if ACTIVE in users:
            assert REMOVED not in users, "deleted queue input reached the provider"
            if STEER not in users:
                assert not outputs and QUEUED not in users
                return "controls-active", call(PROBE, TOOL["name"], CHILD_ARGUMENTS)
            assert json.loads(outputs[PROBE]) == {"sample": SAMPLE}, "preview result missing after steer"
            if QUEUED in users:
                assert "steered-reply" in messages(inputs, "assistant"), "queued input reached the active turn"
                return "controls-queued", answer("queued-reply")
            return "controls-steered", answer("steered-reply")
        if PLAN_INPUT in users:
            assert not outputs
            assert any("<collaboration_mode>" in part["text"] and "<proposed_plan>" in part["text"]
                       for item in inputs if item.get("role") == "developer"
                       for part in item["content"] if part.get("type") == "input_text"), "missing native plan rules"
            item = answer("native-plan")
            item["content"][0]["text"] = "Review\n<proposed_plan>\n" + PLAN_TEXT + "</proposed_plan>\nReady."
            return "controls-plan", item
        if PARENT not in users:
            assert delivery(inputs, False, "NEW_TASK", "/root", "/root/worker", CHILD) == 1
            assert not any(row.get("call_id") == INSPECT for row in inputs), "inherited parent history"
            if not outputs:
                assert any(t["type"] == "function" and t["name"] == TOOL["name"] for t in body["tools"])
                return "child-inspect", call(CHILD_INSPECT, TOOL["name"], CHILD_ARGUMENTS)
            assert json.loads(outputs[CHILD_INSPECT]) == {"sample": SAMPLE}
            if PERMISSIONS not in outputs:
                return "child-request", call(PERMISSIONS, "request_permissions",
                                             {"permissions": {"file_system": {"write": ["."]}}},
                                             namespace="permissions")
            decision = json.loads(outputs[PERMISSIONS])
            assert decision["scope"] == "turn" and not any(decision["permissions"].values())
            return "child", answer(CHILD_REPLY)
        if not outputs:
            assert any(t["type"] == "function" and t["name"] == TOOL["name"] for t in body["tools"])
            group, = [t for t in body["tools"] if t["type"] == "namespace" and t["name"] == "collaboration"]
            assert {"spawn_agent", "wait_agent"} <= {t["name"] for t in group["tools"]}
            return "inspect", call(INSPECT, TOOL["name"], ARGUMENTS)
        assert outputs[INSPECT] == "fixture-missing-file", "tool failure did not reach the next step"
        if SPAWN not in outputs:
            return "spawn", call(SPAWN, "spawn_agent", {"task_name": "worker", "message": CHILD,
                                                         "fork_turns": "none"}, namespace="collaboration",
                                 encrypted_function_args=[])
        assert json.loads(outputs[SPAWN])["task_name"] == "/root/worker"
        received = delivery(inputs, False, "FINAL_ANSWER", "/root/worker", "/root", CHILD_REPLY)
        if not received and WAIT not in outputs:
            return "wait", call(WAIT, "wait_agent", {"timeout_ms": 10000}, namespace="collaboration")
        assert received == 1, "parent did not observe the child completion"
        return "parent", answer(PARENT_REPLY)


def verify_mail(exe, root, peer, projected):
    exchange = Exchange(projected, call, answer)
    home, work = root / (exchange.prefix + "home"), root / (exchange.prefix + "work")
    home.mkdir()
    work.mkdir()
    sample = work / CHILD_ARGUMENTS["path"]
    sample.write_text(SAMPLE, encoding="ascii")
    options = thread_options(peer, work)
    options["model"] = exchange.model
    if projected:
        provider = options["config"]["model_providers"][options["modelProvider"]]
        provider["capabilities"] = {"plaintext_agent_messages": True}
    peer.exchange = exchange
    try:
        with native(exe, home, peer) as server:
            parent = confirm(server.request("thread/start", **options, historyMode="paginated", dynamicTools=[TOOL]), options)
            turn = start_input(server, parent, exchange.question)["id"]

            def complete(message):
                params = message.get("params", {})
                if message.get("method") == "item/tool/call":
                    return True
                if params.get("threadId") != parent:
                    return False
                if message.get("method") == "turn/completed":
                    return True
                item = params.get("item", {})
                if message.get("method") == "item/started" and item.get("tool") == "wait":
                    assert params["turnId"] == turn
                    if item["id"] == "terminal":
                        exchange.mark("enter-terminal")
                        return False
                    gate = item["id"].removeprefix("wait-")
                    assert not exchange.gates[gate].is_set()
                    exchange.mark(item["id"])
                    exchange.gates[gate].set()
                return False

            # The child is still sampling when the root sends its message. Its
            # first tool output makes the native session read the mailbox again.
            probe = server.until(exchange.prefix + "probe", complete)
            assert probe["method"] == "item/tool/call"
            params = probe["params"]
            assert params["callId"] == "probe" and params["tool"] == TOOL["name"]
            assert params["arguments"] == CHILD_ARGUMENTS
            server.send({"id": probe["id"], "result": {"success": True, "structuredContent": {
                "sample": sample.read_text(encoding="ascii")}}})
            done = server.until(exchange.prefix + "summary", complete)["params"]["turn"]
            assert done["id"] == turn and done["status"] == "completed" and not done.get("error")
            assert exchange.replies == ["first", "second", "last"]
            items = [(m["params"]["threadId"], m["params"]["turnId"], m["params"]["item"])
                     for m in server.events if m["method"] == "item/completed"]
            activities = {i["id"]: (thread, tid, i) for thread, tid, i in items
                          if i["type"] == "subAgentActivity"}
            threads = {}
            for label, path in [("all", exchange.FULL), ("none", exchange.FRESH)]:
                thread, tid, activity = activities[label]
                assert (thread, tid) == (parent, turn)
                assert activity["kind"] == "started" and activity["agentPath"] == path
                threads[label] = activity["agentThreadId"]
            assert len({parent, *threads.values()}) == 3
            for label, sender, receiver in [("send", parent, threads["none"]), ("follow", parent, threads["none"])]:
                source, _, activity = activities[label]
                assert source == sender and activity["kind"] == "interacted" and activity["agentThreadId"] == receiver
            for thread, answers in [(threads["none"], ["first", "last"]), (threads["all"], ["second"]),
                                    (parent, ["summary"])]:
                outputs = [(tid, i["text"]) for owner, tid, i in items
                           if owner == thread and i["type"] == "agentMessage"]
                expected = ["-".join(exchange.tokens[k] for k in exchange.replies)] if thread == parent else [
                    exchange.tokens[k] for k in answers]
                assert [text for _, text in outputs] == expected
                assert len({tid for tid, _ in outputs}) == len(expected)
                assert [m["params"]["turn"]["id"] for m in server.events
                        if m["method"] == "turn/started" and m["params"]["threadId"] == thread
                        ] == [tid for tid, _ in outputs]
            assert params["threadId"] == threads["none"] and params["turnId"] != turn
            # An explicit per-thread policy wins over both bundled defaults. The
            # peer checks actual developer input, not the config sent by the test.
            exchange.override = exchange.prefix + "custom-policy"
            options["config"]["features"] = {"multi_agent_v2": {
                "enabled": True, "multi_agent_mode_hint_text": exchange.override}}
            fresh = confirm(server.request("thread/start", **options, historyMode="paginated"), options)
            assert fresh != parent
            mark = len(server.events)
            row = start_input(server, fresh, exchange.override + "-input")
            ended = notification(server, mark, "turn/completed", fresh)["turn"]
            assert ended["id"] == row["id"] and ended["status"] == "completed" and not ended.get("error")
            assert peer.steps[-1] == exchange.prefix + "override"
            print(exchange.prefix, "observed actions / elapsed ms", exchange.trace, flush=True)
    finally:
        for gate in exchange.gates.values():
            gate.set()
        del peer.exchange


def environment(home):
    tmp = home / ".tmp"
    tmp.mkdir(exist_ok=True)
    env = dict(CODEX_HOME=str(home), USERPROFILE=str(home), HOME=str(home), APPDATA=str(home),
               LOCALAPPDATA=str(home), TEMP=str(tmp), TMP=str(tmp), TMPDIR=str(tmp),
               GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, NO_PROXY="127.0.0.1,localhost",
               HTTP_PROXY="http://127.0.0.1:9", HTTPS_PROXY="http://127.0.0.1:9", ALL_PROXY="http://127.0.0.1:9")
    if os.name == "nt":
        import ctypes
        buffer = ctypes.create_unicode_buffer(261)
        assert 0 < ctypes.windll.kernel32.GetSystemDirectoryW(buffer, len(buffer)) < len(buffer)
        system = Path(buffer.value)
        env.update(SystemRoot=str(system.parent), WINDIR=str(system.parent), SystemDrive=system.drive,
                   ComSpec=str(system / "cmd.exe"), PATHEXT=".COM;.EXE;.BAT;.CMD",
                   PATH=os.pathsep.join(map(str, (system, system.parent, system / "Wbem",
                                                   system / "WindowsPowerShell/v1.0"))))
    else:
        env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
    return env


class AppServer:
    def __init__(self, proc, peer):
        self.proc = proc
        self.peer = peer
        self.events = []
        self.seq = 0
        self.inbox = queue.Queue()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        try:
            for line in self.proc.stdout:
                self.inbox.put(json.loads(line))
        finally:
            self.inbox.put(None)

    def send(self, message):
        self.proc.stdin.write(encode(message) + b"\n")
        self.proc.stdin.flush()

    def until(self, label, predicate):
        deadline = time.monotonic() + 25
        while True:
            if not self.peer.errors.empty():
                raise self.peer.errors.get()
            try:
                message = self.inbox.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise AssertionError(f"timeout waiting for {label}, steps {self.peer.steps}") from None
            assert message is not None, f"App Server exited during {label}"
            if "method" in message:
                self.events.append(message)
                assert message["method"] != "error", (label, message["params"].get("error", {}).get("message"))
            if predicate(message):
                return message
            if "id" in message:
                raise AssertionError(f"unexpected RPC during {label}: {message.get('method')}")

    def rpc(self, method, **params):
        self.seq += 1
        identity = f"rpc-{self.seq}"
        self.send({"id": identity, "method": method, "params": params})
        return self.until(method, lambda m: m.get("id") == identity and "method" not in m)

    def request(self, method, **params):
        reply = self.rpc(method, **params)
        assert "result" in reply, (method, reply.get("error", {}).get("message"))
        return reply["result"]

    def pages(self, method, **params):
        cursors = set()
        while True:
            page = self.request(method, limit=2, sortDirection="asc", **params)
            yield from page["data"]
            cursor = page.get("nextCursor")
            if not cursor:
                break
            assert cursor not in cursors, "native cursor did not advance"
            cursors.add(cursor)
            params["cursor"] = cursor


@contextmanager
def native(exe, home, peer, *, settings=()):
    args = [exe, "-c", "features.multi_agent_v2.enabled=true", "-c", "agents.enabled=true",
            "-c", "features.multi_agent_v2_dynamic_tools=true", "-c", "features.request_permissions_tool=true",
            "-c", "features.plugins=false", "-c", "check_for_update_on_startup=false",
            "-c", "analytics.enabled=false"]
    if os.name == "nt":
        args.extend(["-c", 'windows.sandbox="unelevated"'])
    for setting in settings:
        args.extend(["-c", setting])
    args.extend(["app-server", "--listen", "stdio://"])
    with subprocess.Popen(args, cwd=home, env=environment(home), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as proc:
        server = AppServer(proc, peer)
        try:
            info = server.request("initialize", clientInfo={"name": "gamesprout_agent", "version": "1.0"},
                                  capabilities={"experimentalApi": True, "requiredHumanApproval": True,
                                                "optOutNotificationMethods": ["turn/diff/updated"]})
            assert Path(info["codexHome"]).samefile(home)
            server.send({"method": "initialized"})
            yield server
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
            finally:
                server.reader.join()
        assert proc.returncode == 0, f"native shutdown returned {proc.returncode}"


def thread_options(peer, work):
    endpoint = f"http://127.0.0.1:{peer.server_port}/v1"
    provider = "agentapp_" + hashlib.sha256(encode(["offline", endpoint])).hexdigest()
    config = {"model_providers": {provider: {
        "name": provider, "base_url": endpoint, "wire_api": "responses",
        "requires_openai_auth": False, "supports_websockets": False,
        "experimental_bearer_token": "test-only"}}, "model_context_window": 131072}
    return dict(model=MODEL, modelProvider=provider, config=config, cwd=str(work),
                sandbox="read-only", approvalPolicy="on-request")


def confirm(reply, options):
    for field in ("model", "modelProvider", "approvalPolicy"):
        assert reply[field] == options[field], f"unexpected {field}"
    assert reply["approvalsReviewer"] == "user"
    policy = reply["sandbox"]
    assert policy["type"] == "readOnly" and not policy["networkAccess"]
    assert Path(reply["cwd"]).samefile(options["cwd"])
    return reply["thread"]["id"]


def start_input(server, thread, text):
    """An idle native queue starts its head without a client-issued turn."""
    mark = len(server.events)
    client = "client-" + text
    row = server.request("thread/queue/add", threadId=thread, clientUserMessageId=client,
                         input=[dict(type="text", text=text)])["queuedSubmission"]
    assert row["id"] and row["clientUserMessageId"] == client
    turn = notification(server, mark, "turn/started", thread)["turn"]
    assert turn["status"] == "inProgress" and turn["id"]
    item = notification(server, mark, "item/started", thread)
    assert item["turnId"] == turn["id"] and item["item"]["type"] == "userMessage"
    assert item["item"]["clientId"] == client and item["item"]["content"] == row["input"]
    assert [part["text"] for part in row["input"]] == [text]
    return turn


def run_turn(server, work, options):
    result = server.request("thread/start", **options, historyMode="paginated", dynamicTools=[TOOL])
    parent = confirm(result, options)
    turn = start_input(server, parent, PARENT)["id"]
    request = server.until("dynamic inspection", lambda m: m.get("method") == "item/tool/call")
    params = request["params"]
    assert params["threadId"] == parent and params["turnId"] == turn and params["callId"] == INSPECT
    assert params["tool"] == TOOL["name"] and params["arguments"] == ARGUMENTS
    try:
        (work / params["arguments"]["path"]).read_bytes()
    except FileNotFoundError:
        server.send({"id": request["id"], "result": {"success": False, "errorMessage": "fixture-missing-file"}})
    else:
        raise AssertionError("inspection unexpectedly found the missing file")

    child_call = server.until("child inspection", lambda m: m.get("method") == "item/tool/call")
    args = child_call["params"]
    child, child_turn = args["threadId"], args["turnId"]
    assert child and child != parent and child_turn and child_turn != turn
    # Check the identity available to the client at dispatch time, not only
    # what becomes visible when the parent eventually completes.
    assert any(e["method"] in ("item/started", "item/completed") and e["params"]["threadId"] == parent
               and e["params"]["turnId"] == turn and e["params"]["item"]["type"] == "subAgentActivity"
               and e["params"]["item"]["kind"] == "started" and e["params"]["item"]["agentThreadId"] == child
               for e in server.events), "no native parent binding before the child tool request"
    assert args["callId"] == CHILD_INSPECT and args["tool"] == TOOL["name"] and args.get("namespace") is None
    assert args["arguments"] == CHILD_ARGUMENTS
    content = (work / args["arguments"]["path"]).read_text(encoding="ascii")
    server.send({"id": child_call["id"], "result": {"success": True, "structuredContent": {"sample": content}}})
    approval = server.until("child permission request", lambda m: m.get("method") == "item/permissions/requestApproval")
    args = approval["params"]
    assert args["threadId"] == child and args["turnId"] == child_turn and args["itemId"] == PERMISSIONS
    assert Path(args["cwd"]).samefile(work) and args["permissions"]
    server.send({"id": approval["id"], "result": {"permissions": {}, "scope": "turn"}})

    end = server.until("parent completion", lambda m: m.get("method") == "turn/completed"
                       and m["params"]["threadId"] == parent)["params"]["turn"]
    assert end["id"] == turn and end["status"] == "completed" and not end.get("error")
    completed = [event["params"]["item"] for event in server.events
                 if event["method"] == "item/completed" and event["params"]["threadId"] == parent
                 and event["params"]["turnId"] == turn]
    failed, = [item for item in completed if item["type"] == "dynamicToolCall" and item["id"] == INSPECT]
    assert failed["status"] == "failed" and failed["success"] is False
    activity, = [item for item in completed if item["type"] == "subAgentActivity" and item["id"] == SPAWN]
    assert child == activity["agentThreadId"] and activity["agentPath"] == "/root/worker"
    inspected, = [event["params"]["item"] for event in server.events
                  if event["method"] == "item/completed" and event["params"]["threadId"] == child
                  and event["params"]["turnId"] == child_turn and event["params"]["item"]["id"] == CHILD_INSPECT]
    assert inspected["type"] == "dynamicToolCall" and inspected["success"] is True and inspected["status"] == "completed"
    assert any(e["method"] == "serverRequest/resolved" and e["params"]["threadId"] == child
               and e["params"]["requestId"] == approval["id"] for e in server.events)
    assert any(i["type"] == "agentMessage" and i["text"] == PARENT_REPLY for i in completed)
    return parent, turn, child, child_turn


def history(server, thread):
    turn, = server.pages("thread/turns/list", threadId=thread, itemsView="notLoaded")
    assert turn["id"] and turn["status"] == "completed" and not turn.get("error")
    items = []
    for row in server.pages("thread/items/list", threadId=thread, turnId=turn["id"]):
        assert row["turnId"] == turn["id"]
        items.append(row["item"])
    return turn["id"], items


def describe(entries, parent, child):
    def identity(key):
        return {parent: "root", child: "agent", None: None}.get(key, "other")
    return [dict(id=identity(t["id"]), type=t.get("status", {}).get("type"),
                 source=next(iter(t["source"]), None) if isinstance(t.get("source"), dict) else t.get("source"),
                 parent=identity(t.get("parentThreadId")), name=t.get("name")) for t in entries]


def verify(exe, root, peer):
    home, work = root / "home", root / "work"
    home.mkdir()
    work.mkdir()
    sample = work / CHILD_ARGUMENTS["path"]
    sample.write_text(SAMPLE, encoding="ascii")
    options = thread_options(peer, work)
    title = "离线会话 · retained title"
    listing = dict(cwd=str(work), modelProviders=[], sourceKinds=["vscode", "appServer", "subAgent",
                                                                "subAgentThreadSpawn"])
    with native(exe, home, peer) as server:
        parent, turn, child, original_child_turn = run_turn(server, work, options)
        assert server.request("thread/name/set", threadId=parent, name=title) == {}
        renamed = server.until("rename", lambda m: m.get("method") == "thread/name/updated"
                               and m["params"]["threadId"] == parent)
        assert renamed["params"]["threadName"] == title
        assert server.request("thread/read", threadId=parent, includeTurns=False)["thread"]["name"] == title
        saved_state = check_read_state(server, parent)
    steps = peer.steps.copy()
    assert [s for s in steps if s != "wait"] == [
        "inspect", "spawn", "child-inspect", "child-request", "child", "parent"], steps
    # Start a new process. Neither the child id nor its history is injected on resume.
    with native(exe, home, peer) as server:
        listed = list(server.pages("thread/list", **listing))
        assert server.request("thread/read", threadId=parent, includeTurns=False)["readState"] == saved_state
        tree = server.request("thread/list", ancestorThreadId=parent, limit=100, sortKey="updated_at")
        assert tree["nextCursor"] is None
        descendants = tree["data"]
        print("cold project list", describe(listed, parent, child), "descendants",
              describe(descendants, parent, child), flush=True)
        # The project list filters out empty previews. Its ancestry query
        # includes the agent even though it has no standalone user prompt.
        assert [t["id"] for t in listed] == [parent] and listed[0]["name"] == title
        assert [(t["id"], t["parentThreadId"]) for t in descendants] == [(child, parent)]
        page = dict(limit=12, sortDirection="desc", itemsView="notLoaded")
        result = server.request("thread/resume", **options, threadId=parent, excludeTurns=True,
                                initialTurnsPage=page)
        assert confirm(result, options) == parent and not result["thread"]["turns"]
        assert result["thread"]["name"] == title
        listed_page = server.request("thread/turns/list", threadId=parent, **page)
        # The standalone list also returns the revision and per-turn metadata.
        assert listed_page.pop("itemsRevision")
        for row in listed_page["data"]:
            assert row.pop("metadata") is None
        assert result["initialTurnsPage"] == listed_page
        head, = result["initialTurnsPage"]["data"]
        assert head["id"] == turn and head["itemsView"] == "notLoaded" and not head["items"]
        restored, items = history(server, parent)
        assert restored == turn and any(i["type"] == "agentMessage" and i["text"] == PARENT_REPLY for i in items)
        check_search(server, parent, turn, items)
        activity, = [item for item in items if item["type"] == "subAgentActivity" and item["id"] == SPAWN]
        assert activity["agentThreadId"] == child
        child_info = server.request("thread/read", threadId=child, includeTurns=False)["thread"]
        assert child_info["id"] == child and child_info["parentThreadId"] == parent
        child_turn, child_items = history(server, child)
        assert child_turn == original_child_turn
        assert all(part.get("text") != PARENT for item in child_items if item["type"] == "userMessage"
                   for part in item["content"])
        assert any(i["type"] == "agentMessage" and i["text"] == CHILD_REPLY for i in child_items)
        check = server.request("thread/list", ancestorThreadId=parent, limit=100)
        assert check["nextCursor"] is None
        agent, = check["data"]
        assert agent["id"] == child and agent["parentThreadId"] == parent
        assert agent["status"]["type"] in ("idle", "notLoaded")
        assert server.request("thread/delete", threadId=parent) == {}
        for expected in (child, parent):
            deleted = server.until("subtree deletion", lambda m: m.get("method") == "thread/deleted")
            assert deleted["params"]["threadId"] == expected
        assert not list(server.pages("thread/list", **listing))
        assert not list(server.pages("thread/list", ancestorThreadId=parent))
    with native(exe, home, peer) as server:
        for archived in (False, True):
            assert not list(server.pages("thread/list", archived=archived, **listing)), "deleted subtree returned"
            assert not list(server.pages("thread/list", archived=archived, ancestorThreadId=parent))
        # A child without a preview can be missing from both lists but still readable by ID.
        for label, identity in (("root", parent), ("agent", child)):
            reply = server.rpc("thread/read", threadId=identity, includeTurns=False)
            assert "result" not in reply and reply["error"]["code"] == -32600, (label, "expected missing thread")
    assert peer.steps == steps, "read-only recovery generated new model requests"
    assert list(work.iterdir()) == [sample] and sample.read_text(encoding="ascii") == SAMPLE


def notification(server, start, method, thread):
    # The notification may have preceded the corresponding RPC result.
    def matches(event):
        return event.get("method") == method and event["params"]["threadId"] == thread

    for event in server.events[start:]:
        if matches(event):
            return event["params"]
    return server.until(method, matches)["params"]


def check_read_state(server, thread):
    def read():
        return server.request("thread/read", threadId=thread, includeTurns=False)["readState"]

    def update(previous, operation):
        mark = len(server.events)
        state = server.request("thread/readState/update", threadId=thread, expectedRevision=previous["revision"],
                               operation={"type": operation})["readState"]
        assert state["revision"] and state["revision"] != previous["revision"]
        assert state["firstUnread"] == ({"type": "threadStart"} if operation == "unread" else None)
        assert notification(server, mark, "thread/readState/changed", thread)["readState"] == state == read()
        return state

    first = read()
    assert first["revision"] and read() == first
    marked = update(first, "unread")
    stale = server.rpc("thread/readState/update", threadId=thread, expectedRevision=first["revision"],
                       operation={"type": "read"})
    assert "result" not in stale and stale["error"]["code"] == -32600
    assert stale["error"]["data"] == {"reason": "readStateConflict", "readState": marked}
    assert read() == marked
    return update(marked, "read")


def check_search(server, thread, turn, items):
    # The two visible messages share a substring. A tool response is not a
    # visible message even though it reached the loopback service.
    found = server.request("thread/searchOccurrences", threadId=thread, searchTerm="PARENT", limit=1)
    assert found["nextCursor"]
    second = server.request("thread/searchOccurrences", threadId=thread, searchTerm="PARENT", limit=1,
                            cursor=found["nextCursor"])
    assert second["nextCursor"] is None
    for page, kind, text in [(found, "userMessage", PARENT), (second, "agentMessage", PARENT_REPLY)]:
        row, = page["data"]
        assert row["turnId"] == turn and row["turnCursor"] and text in row["snippet"]
        assert any(item["id"] == row["itemId"] and item["type"] == kind for item in items)
        span = row["snippetMatchRange"]
        assert row["snippet"][span["start"]:span["end"]].lower() == "parent"
    assert not server.request("thread/searchOccurrences", threadId=thread, searchTerm="fixture-missing-file")["data"]
    print("Native history: matching visible messages and read state revisions verified", flush=True)


def verify_profiles(exe, root, peer):
    # Both names have the same legacy sandbox. Only activePermissionProfile
    # can prove which one the native thread actually selected.
    home, work = root / "profile-home", root / "profile-work"
    home.mkdir()
    work.mkdir()
    (home / "config.toml").write_text(
        "default_permissions = ':read-only'\n"
        "[permissions.audit]\nextends = ':read-only'\n"
        "[permissions.review]\nextends = ':read-only'\n", encoding="ascii")
    options = thread_options(peer, work)
    del options["sandbox"]
    begin = len(peer.steps)

    def check(result, selected):
        thread = confirm(result, options)
        assert result["activePermissionProfile"] == {"id": selected, "extends": ":read-only"}
        assert result["thread"]["projectId"] == project
        return thread

    with native(exe, home, peer) as server:
        project = server.request("project/create", name="Native profiles", roots=[{"path": str(work)}],
                                 idempotencyKey="profile-fixture")["project"]["id"]
        assert project
        catalog = server.request("permissionProfile/list", cwd=str(work))
        assert not catalog["nextCursor"]
        allowed = {row["id"] for row in catalog["data"] if row["allowed"] is True}
        assert {"audit", "review"} <= allowed
        started = server.request("thread/start", **options, permissions="audit", projectId=project,
                                 historyMode="paginated")
        thread = check(started, "audit")
        refused = server.rpc("thread/settings/update", threadId=thread, permissions="review",
                             sandboxPolicy=dict(type="readOnly", networkAccess=False))
        assert "result" not in refused and refused["error"]["code"] == -32600
        mark = len(server.events)
        assert server.request("thread/settings/update", threadId=thread, permissions="review",
                              approvalPolicy="on-request") == {}
        effective = notification(server, mark, "thread/settings/updated", thread)["threadSettings"]
        assert effective["activePermissionProfile"] == {"id": "review", "extends": ":read-only"}
        assert effective["sandboxPolicy"] == started["sandbox"]
        assert effective["approvalPolicy"] == "on-request" and effective["approvalsReviewer"] == "user"
        assert Path(effective["cwd"]).samefile(work) and len(peer.steps) == begin
        mark = len(server.events)
        turn = start_input(server, thread, PROFILE_INPUT)
        finished = notification(server, mark, "turn/completed", thread)["turn"]
        assert finished["id"] == turn["id"] and finished["status"] == "completed" and not finished.get("error")
        check_queue(server, thread, [])
        # A loaded thread ignores overrides. Its actual identity wins.
        hot = server.request("thread/resume", **options, threadId=thread, permissions="audit", excludeTurns=True)
        assert check(hot, "review") == thread
    with native(exe, home, peer) as server:
        # No permission override when reopening a persisted native selection.
        restored = {k: v for k, v in options.items() if k != "approvalPolicy"}
        cold = server.request("thread/resume", **restored, threadId=thread, excludeTurns=True)
        assert check(cold, "review") == thread
        fork = server.request("thread/fork", **options, threadId=thread, permissions="audit", excludeTurns=True)
        assert check(fork, "audit") != thread and fork["thread"]["forkedFromId"] == thread
        assert check(server.request("thread/resume", threadId=thread, excludeTurns=True), "review") == thread
    assert peer.steps[begin:] == ["profile-selection"] and not list(work.iterdir())
    print("Named permissions: start, settings, warm and cold resume, and isolated fork verified", flush=True)


def check_catalogs(server, work):
    profiles = server.request("permissionProfile/list", cwd=str(work), limit=2)
    assert len(profiles["data"]) == 2 and profiles["nextCursor"]
    more = server.request("permissionProfile/list", cwd=str(work), limit=2, cursor=profiles["nextCursor"])
    assert more["nextCursor"] is None
    assert [(row["id"], row["allowed"]) for row in profiles["data"] + more["data"]] == [
        (":read-only", True), (":workspace", True), (":danger-full-access", True)]

    root = work.parent / "extra-skills"
    document = root / "local-summary" / "SKILL.md"
    document.parent.mkdir(parents=True)
    document.write_text("---\nname: local-summary\ndescription: Describe the offline sample.\n---\nSummarize.\n",
                        encoding="utf-8")
    assert server.request("skills/extraRoots/set", extraRoots=[str(root)]) == {}

    def skill():
        group, = server.request("skills/list", cwds=[str(work)], forceReload=True)["data"]
        assert Path(group["cwd"]).samefile(work)
        row, = [s for s in group["skills"] if s["name"] == "local-summary"]
        assert Path(row["path"]).samefile(document) and row["scope"] and row["description"]
        return row

    row = skill()
    assert row["enabled"] is True
    for enabled in (False, True):
        receipt = server.request("skills/config/write", path=row["path"], enabled=enabled)
        assert receipt["effectiveEnabled"] is enabled
        refreshed = skill()
        assert refreshed["enabled"] is enabled and refreshed["path"] == row["path"]
    print("Native catalogs: permission profiles and path-based skill toggles verified", flush=True)


def run_plan(server, thread):
    start = len(server.events)
    turn = start_input(server, thread, PLAN_INPUT)
    assert turn["id"] and turn["status"] == "inProgress"
    end = notification(server, start, "turn/completed", thread)["turn"]
    assert end["id"] == turn["id"] and end["status"] == "completed" and not end.get("error")
    items = [event for event in server.events[start:]
             if event["method"] in ("item/started", "item/completed", "item/plan/delta")
             and event["params"]["threadId"] == thread and event["params"]["turnId"] == turn["id"]]
    opened, = [e["params"]["item"] for e in items
               if e["method"] == "item/started" and e["params"]["item"]["type"] == "plan"]
    plan, = [e["params"]["item"] for e in items
             if e["method"] == "item/completed" and e["params"]["item"]["type"] == "plan"]
    assert opened["id"] and plan["id"] == opened["id"] and plan["text"] == PLAN_TEXT, plan
    deltas = [e["params"] for e in items if e["method"] == "item/plan/delta"]
    assert deltas and all(d["itemId"] == plan["id"] for d in deltas)
    assert "".join(d["delta"] for d in deltas) == plan["text"]


def check_settings(server, thread, options):
    def update(mode, policy, **fields):
        start = len(server.events)
        assert server.request("thread/settings/update", threadId=thread, **fields) == {}
        settings = notification(server, start, "thread/settings/updated", thread)["threadSettings"]
        assert Path(settings["cwd"]).samefile(options["cwd"])
        assert settings["model"] == fields.get("model", MODEL) and settings["modelProvider"] == options["modelProvider"]
        assert settings["approvalPolicy"] == fields.get("approvalPolicy", options["approvalPolicy"])
        assert settings["approvalsReviewer"] == "user"
        assert settings["sandboxPolicy"]["type"] == policy
        if policy != "dangerFullAccess":
            assert settings["sandboxPolicy"]["networkAccess"] is False
        assert settings["collaborationMode"]["mode"] == mode
        assert settings["collaborationMode"]["settings"]["model"] == settings["model"]
        if mode == "default":
            check_queue(server, thread, [])
            result = server.request("thread/resume", threadId=thread, excludeTurns=True)
            assert result["thread"]["id"] == thread and result["thread"]["status"]["type"] == "idle"
            assert not result["thread"]["turns"] and Path(result["cwd"]).samefile(options["cwd"])
            assert all(result[key] == settings[key] for key in ("model", "modelProvider", "approvalPolicy", "approvalsReviewer",
                                                               "collaborationMode"))
            assert result["sandbox"] == settings["sandboxPolicy"]

    model = dict(model=MODEL, reasoning_effort="medium", developer_instructions=None)
    begin = len(server.peer.steps)
    update("plan", "readOnly", collaborationMode=dict(mode="plan", settings=model))
    for policy in ("workspaceWrite", "readOnly"):
        update("plan", policy, sandboxPolicy=dict(type=policy, networkAccess=False),
               approvalPolicy=options["approvalPolicy"])
    assert len(server.peer.steps) == begin, "settings started a turn"
    run_plan(server, thread)
    assert server.peer.steps[begin:] == ["controls-plan"]
    update("default", "readOnly", collaborationMode=dict(mode="default", settings=model))
    # Each update waits for both the reply and the effective native settings
    # before the next one. No inference is made at elevated access.
    update("default", "dangerFullAccess", approvalPolicy="never", sandboxPolicy=dict(type="dangerFullAccess"))
    update("default", "readOnly", approvalPolicy="on-request", sandboxPolicy=dict(type="readOnly", networkAccess=False))
    # A successful unsubscribe can leave the thread loaded. Reattach to
    # the original effective configuration before the same-provider switch.
    released = server.request("thread/unsubscribe", threadId=thread)
    assert released["status"] == "unsubscribed"
    loaded = server.request("thread/loaded/list")
    assert loaded["nextCursor"] is None and thread in loaded["data"]
    check_queue(server, thread, [])
    restored = server.request("thread/resume", threadId=thread, excludeTurns=True)
    assert confirm(restored, options) == thread and restored["thread"]["status"]["type"] == "idle"
    assert restored["thread"]["canAcceptDirectInput"] is True
    update("default", "readOnly", model="gpt-5.4")
    update("default", "readOnly", model=MODEL)
    assert server.peer.steps[begin:] == ["controls-plan"]
    print("Native settings: permissions, same-provider switch and read-back verified without inference", flush=True)


def check_queue(server, thread, expected):
    page = server.request("thread/queue/list", threadId=thread)
    assert page["manualStart"] is False and page["nextCursor"] is None, page
    assert page["data"] == expected, page
    return page["data"]


def check_terminals(server, work, options, other):
    # A separate test thread with two fixed, self-expiring commands. Never
    # enumerate OS processes, load a login profile or use a PID to terminate.
    terminal = dict(options, sandbox="danger-full-access", approvalPolicy="never")
    if os.name == "nt":
        # Windows PowerShell may otherwise create its module cache relative
        # to cwd when Codex starts a shell with a filtered environment.
        cache = work.parent / "terminal-cache"
        cache.mkdir()
        terminal["config"] = dict(options["config"], shell_environment_policy={"set": {
            "LOCALAPPDATA": str(cache), "PSModuleAnalysisCachePath": str(cache / "ModuleAnalysisCache")}})
    result = server.request("thread/start", **terminal, historyMode="paginated")
    thread = result["thread"]["id"]
    assert thread and thread != other and Path(result["cwd"]).samefile(work)
    assert result["sandbox"]["type"] == "dangerFullAccess" and result["approvalPolicy"] == "never"
    assert result["approvalsReviewer"] == "user" and result["modelProvider"] == options["modelProvider"]
    assert result["model"] == options["model"]
    mark = len(server.events)
    turn = start_input(server, thread, TERMINAL_INPUT)
    finished = notification(server, mark, "turn/completed", thread)["turn"]
    assert finished["id"] == turn["id"] and finished["status"] == "completed" and not finished.get("error")
    started = {event["params"]["item"]["id"]: event["params"]["item"]["processId"]
               for event in server.events[mark:]
               if event["method"] == "item/started" and event["params"]["threadId"] == thread
               and event["params"]["turnId"] == turn["id"] and event["params"]["item"]["type"] == "commandExecution"}
    assert set(started) == set(TERMINAL_CALLS) and len(set(started.values())) == 2
    method = "thread/backgroundTerminals/list"
    page = server.request(method, threadId=thread, limit=1)
    first, = page["data"]
    assert page["nextCursor"]
    last = server.request(method, threadId=thread, limit=1, cursor=page["nextCursor"])
    second, = last["data"]
    assert last["nextCursor"] is None and first["processId"] != second["processId"]
    for row in (first, second):
        assert row["processId"] == started[row["itemId"]] and row["processId"]
        assert Path(row["cwd"]).samefile(work) and SLEEP in row["command"]
    terminate = "thread/backgroundTerminals/terminate"
    assert server.request(method, threadId=other)["data"] == []
    assert server.request(terminate, threadId=other, processId=first["processId"]) == {"terminated": False}
    assert server.request(method, threadId=thread)["data"] == [first, second]
    assert server.request(terminate, threadId=thread, processId=first["processId"]) == {"terminated": True}
    assert server.request(method, threadId=thread)["data"] == [second]
    assert server.request("thread/backgroundTerminals/clean", threadId=thread) == {}
    # Clean only acknowledges submission. Observe the native list, without
    # reissuing the cleanup or waiting long enough for natural expiration.
    deadline = time.monotonic() + 5
    while server.request(method, threadId=thread)["data"]:
        assert time.monotonic() < deadline, "native cleanup did not remove the remaining process"
        time.sleep(0.05)
    print("Native background terminals: identity, pagination, thread isolation, terminate and clean verified", flush=True)


def edit_queue(server, thread):
    def add(text):
        start = len(server.events)
        client = "client-" + text
        row = server.request("thread/queue/add", threadId=thread, clientUserMessageId=client,
                             input=[dict(type="text", text=text)])["queuedSubmission"]
        assert row["id"] and row["clientUserMessageId"] == client
        part, = row["input"]
        assert part["type"] == "text" and part["text"] == text
        notification(server, start, "thread/queue/changed", thread)
        return row

    check_queue(server, thread, [])
    removed = add(REMOVED)
    draft = add("before-queue-edit")
    start = len(server.events)
    kept = server.request("thread/queue/update", threadId=thread, queuedSubmissionId=draft["id"],
                          input=[dict(type="text", text=QUEUED)])["queuedSubmission"]
    assert (kept["id"], kept["clientUserMessageId"]) == (draft["id"], draft["clientUserMessageId"])
    assert [part["text"] for part in kept["input"]] == [QUEUED]
    notification(server, start, "thread/queue/changed", thread)
    assert removed["id"] != kept["id"]
    check_queue(server, thread, [removed, kept])
    start = len(server.events)
    assert server.request("thread/queue/reorder", threadId=thread, queuedSubmissionIds=[kept["id"], removed["id"]]) == {}
    notification(server, start, "thread/queue/changed", thread)
    check_queue(server, thread, [kept, removed])
    start = len(server.events)
    result = server.request("thread/queue/delete", threadId=thread, queuedSubmissionId=removed["id"])
    assert result["deleted"] is True
    notification(server, start, "thread/queue/changed", thread)
    check_queue(server, thread, [kept])
    # Select the second row from the native list, leaving the head for auto-start.
    selected = add(STEER)
    assert selected["id"] not in (removed["id"], kept["id"])
    return check_queue(server, thread, [kept, selected])


def verify_controls(exe, root, peer):
    home, work = root / "control-home", root / "control-work"
    home.mkdir()
    work.mkdir()
    sample = work / CHILD_ARGUMENTS["path"]
    sample.write_text(SAMPLE, encoding="ascii")
    options = thread_options(peer, work)
    peer.received, peer.respond = threading.Event(), threading.Event()
    begin = len(peer.steps)
    with native(exe, home, peer) as server:
        check_catalogs(server, work)
        result = server.request("thread/start", **options, historyMode="paginated", dynamicTools=[TOOL])
        thread = confirm(result, options)
        check_settings(server, thread, options)
        begin += 1  # One explicitly submitted Plan turn precedes the control scenario.
        control_events = len(server.events)
        assert len(peer.steps) == begin, "settings started a turn"
        try:
            active = start_input(server, thread, ACTIVE)
            assert active["status"] == "inProgress" and active["id"]
            assert peer.received.wait(25), "first request did not reach the loopback provider"
            kept, selected = edit_queue(server, thread)
            assert peer.steps[begin:] == ["controls-active"]
        finally:
            peer.respond.set()

        # Steer at a real dynamic call boundary, after the HTTP response has settled.
        probe = server.until("active preview", lambda m: m.get("method") == "item/tool/call")
        params = probe["params"]
        assert params["threadId"] == thread and params["turnId"] == active["id"]
        assert params["callId"] == PROBE and params["tool"] == TOOL["name"] and params["arguments"] == CHILD_ARGUMENTS
        start = len(server.events)
        deleted = server.request("thread/queue/delete", threadId=thread, queuedSubmissionId=selected["id"])
        assert deleted["deleted"] is True
        steered = server.request("turn/steer", threadId=thread, expectedTurnId=active["id"],
                                 clientUserMessageId=selected["clientUserMessageId"], input=selected["input"])
        assert steered["turnId"] == active["id"]
        notification(server, start, "thread/queue/changed", thread)
        check_queue(server, thread, [kept])
        drain = len(server.events)
        server.send({"id": probe["id"], "result": {"success": True, "structuredContent": {
            "sample": sample.read_text(encoding="ascii")}}})
        # No second turn/start or queue/start. Core must admit the remaining submission.
        server.until("automatic queued completion", lambda m: m.get("method") == "turn/completed"
                     and m["params"]["threadId"] == thread and m["params"]["turn"]["id"] != active["id"])
        notification(server, drain, "thread/queue/changed", thread)
        check_queue(server, thread, [])

        def events(method):
            return [event["params"] for event in server.events[control_events:]
                    if event["method"] == method and event["params"].get("threadId") == thread]

        first, second = [event["turn"] for event in events("turn/completed")]
        assert first["id"] == active["id"] and second["id"] != first["id"]
        assert all(turn["status"] == "completed" and not turn.get("error") for turn in (first, second))
        assert [event["turn"]["id"] for event in events("turn/started")] == [first["id"], second["id"]]
        users = [(e["turnId"], e["item"]) for e in events("item/started") if e["item"]["type"] == "userMessage"]
        assert [(turn, item["content"][0]["text"]) for turn, item in users] == [
            (first["id"], ACTIVE), (first["id"], STEER), (second["id"], QUEUED)]
        assert [(turn, item["content"]) for turn, item in users
                if item.get("clientId") == selected["clientUserMessageId"]] == [(first["id"], selected["input"])]
        assert users[-1][1]["clientId"] == kept["clientUserMessageId"] and users[-1][1]["content"] == kept["input"]
        assert [(e["turnId"], e["item"]["text"]) for e in events("item/completed")
                if e["item"]["type"] == "agentMessage"] == [
                    (first["id"], "steered-reply"), (second["id"], "queued-reply")]
        assert peer.steps[begin:] == ["controls-active", "controls-steered", "controls-queued"], peer.steps
        check_terminals(server, work, options, thread)
    assert peer.steps[begin:] == ["controls-active", "controls-steered", "controls-queued",
                                  *TERMINAL_CALLS, "terminals-running"], peer.steps
    entries = list(work.iterdir())
    assert entries == [sample], [entry.name for entry in entries]
    assert sample.read_bytes() == SAMPLE.encode("ascii")


def verify_interrupted(exe, root, peer, *, retain, cold=False):
    """Automatic queues retain interrupted work until the user starts the head."""
    mode = "cold" if cold else "retained" if retain else "empty"
    home, work = root / (mode + "-home"), root / (mode + "-work")
    home.mkdir()
    work.mkdir()
    options = thread_options(peer, work)
    peer.received, peer.respond = threading.Event(), threading.Event()
    begin = len(peer.steps)
    with ExitStack() as stack:
        server = stack.enter_context(native(exe, home, peer))
        thread = confirm(server.request("thread/start", **options, historyMode="paginated"), options)

        def add(name):
            text = "stop-" + name + "-" + mode
            client = "client-" + text
            row = server.request("thread/queue/add", threadId=thread, clientUserMessageId=client,
                                 input=[dict(type="text", text=text)])["queuedSubmission"]
            assert row["id"] and row["clientUserMessageId"] == client and row["input"][0]["text"] == text
            return row

        try:
            active = start_input(server, thread, "stop-active-" + mode)
            assert peer.received.wait(25)
            pending = [add("retained")] if retain else []
            check_queue(server, thread, pending)
            mark = len(server.events)
            server.request("turn/interrupt", threadId=thread, turnId=active["id"])
            end = notification(server, mark, "turn/completed", thread)["turn"]
            assert end["id"] == active["id"] and end["status"] == "interrupted"
        finally:
            peer.respond.set()
        pending.append(add("fresh"))
        check_queue(server, thread, pending)
        if cold:
            stack.close()
            server = stack.enter_context(native(exe, home, peer))
            check_queue(server, thread, pending)
            result = server.request("thread/resume", threadId=thread, **options, excludeTurns=True,
                                    initialTurnsPage=dict(limit=12, sortDirection="desc", itemsView="notLoaded"))
            assert confirm(result, options) == thread and result["thread"]["status"]["type"] == "idle"
            previous, = result["initialTurnsPage"]["data"]
            assert previous["id"] == active["id"] and previous["status"] == "interrupted"
            check_queue(server, thread, pending)
            pending.append(add("after-resume"))
            check_queue(server, thread, pending)
            assert not any(e["method"] == "turn/started" for e in server.events)
        head = pending[0]
        target = dict(threadId=thread, queuedSubmissionId=head["id"])
        # An explicit turn payload is reserved for a manual-mode queue.
        reply = server.rpc("thread/queue/start", **target,
                           turn=dict(threadId=thread, input=[], clientUserMessageId=head["clientUserMessageId"]))
        assert "result" not in reply and reply["error"]["code"] == -32600
        check_queue(server, thread, pending)
        assert peer.steps[begin:] == ["stop-active-" + mode]
        mark = len(server.events)
        started = server.request("thread/queue/start", **target)["turn"]
        assert started["status"] == "inProgress" and started["id"] != active["id"]
        for row in pending:
            end = notification(server, mark, "turn/completed", thread)["turn"]
            assert end["status"] == "completed" and not end.get("error")
            users = [m["params"]["item"] for m in server.events[mark:]
                     if m["method"] == "item/started" and m["params"]["turnId"] == end["id"]
                     and m["params"]["item"]["type"] == "userMessage"]
            user, = users
            assert user["clientId"] == row["clientUserMessageId"] and user["content"] == row["input"]
            if row is head:
                assert end["id"] == started["id"]
            else:
                assert end["id"] not in (active["id"], started["id"])
            mark = next(i + 1 for i in range(mark, len(server.events))
                        if server.events[i]["method"] == "turn/completed")
        check_queue(server, thread, [])
        assert peer.steps[begin:] == ["stop-active-" + mode] + [row["input"][0]["text"] for row in pending]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    parser.add_argument("--case", choices=("board", "goals", "hooks"))
    args = parser.parse_args()
    exe = args.exe.resolve(strict=True)
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="rpc-") as temp, \
            ThreadingHTTPServer(("127.0.0.1", 0), Responses) as peer:
        peer.lock = threading.Lock()
        peer.errors = queue.Queue()
        peer.steps = []
        service = threading.Thread(target=peer.serve_forever, daemon=True)
        service.start()
        try:
            if args.case:
                if args.case == "board":
                    from NativeBoardChecks import verify as check
                elif args.case == "goals":
                    from NativeGoalChecks import verify as check
                else:
                    from NativeHookChecks import verify as check
                check(exe, Path(temp), peer)
                print("Native", args.case, "verified:", peer.steps, flush=True)
                return
            check_projection()
            verify(exe, Path(temp), peer)
            for projected in (False, True):
                verify_mail(exe, Path(temp), peer, projected)
            verify_profiles(exe, Path(temp), peer)
            verify_controls(exe, Path(temp), peer)
            for retain in (False, True):
                verify_interrupted(exe, Path(temp), peer, retain=retain)
            verify_interrupted(exe, Path(temp), peer, retain=True, cold=True)
        finally:
            peer.shutdown()
            service.join()
            if not peer.errors.empty():
                raise peer.errors.get()
        print("Native read-only turn, tool failure, V2 child and independent cold history:", peer.steps)


if __name__ == "__main__":
    main()
