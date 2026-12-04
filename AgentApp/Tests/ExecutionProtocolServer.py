"""Controlled stdio app-server for the project execution test. All MCP calls target the actual Qt tool server."""
import http.client
import itertools
import json
import os
from pathlib import Path
import sys
import threading
import time
import urllib.parse

root = Path(os.environ["AGENT_PROTOCOL_DIR"])
sys.stdin.reconfigure(encoding="utf-8")
sys.stdout.reconfigure(encoding="utf-8")
stdio_lock = threading.Lock()
numbers = itertools.count()
routes = {}
turns = {}
stop = {}


def send(obj):
    with stdio_lock:
        print(json.dumps(obj), flush=True)


def mark(name, text=""):
    (root / name).write_text(text, encoding="utf-8")


def wait(name):
    deadline = time.monotonic() + 40
    while not (root / name).exists():
        if time.monotonic() > deadline:
            raise TimeoutError(name)
        time.sleep(.02)


def rpc(cfg, method, params, sent=None):
    data = json.dumps({"jsonrpc": "2.0", "id": next(numbers), "method": method, "params": params}).encode()
    route = urllib.parse.urlsplit(cfg["url"])
    connection = http.client.HTTPConnection(route.hostname, route.port, timeout=45)
    try:
        connection.request("POST", route.path, data, {**cfg["http_headers"], "Content-Type": "application/json"})
        if sent:
            mark(sent)
        return json.load(connection.getresponse())["result"]
    finally:
        connection.close()


def tool(thread, turn, call, name, arguments, sent=None):
    meta = {"threadId": thread, "callId": call, "x-codex-turn-metadata": {"turn_id": turn}}
    return rpc(routes[thread], "tools/call", {"name": name, "arguments": arguments, "_meta": meta}, sent)


def assignment(thread, turn, name, kind="read"):
    task = {"kind":kind, "title":name, "goal":name, "scope":".", "input":"Read proof.txt", "acceptance":"Read the fixture"}
    result = tool(thread, turn, name, "delegate_tasks", {"tasks":[task]})
    mark("returned-" + name, json.dumps(result))


def parent_read(thread, turn):
    wait("started-during")
    result = tool(thread, turn, "parent-proof", "read_file", {"path":"proof.txt"}, "sent-parent-proof")
    mark("returned-parent-proof", json.dumps(result))


def classify(prompt):
    if prompt.startswith("【项目协作"):
        return "review" if "验收 R" in prompt.splitlines()[0] else "order"
    for name in ("child1", "child2", "stop1", "stop2", "nativeChild", "discardedChild", "detachedChild"):
        if ("任务：" + name) in prompt:
            return name
    return prompt


def review(thread, turn, review_id, status):
    event = "started" if status == "inProgress" else "completed"
    send({"method": "item/autoApprovalReview/" + event, "params": {
        "threadId": thread, "turnId": turn, "reviewId": review_id, "targetItemId": "target-" + review_id,
        "action": {"type": "command", "command": "fixture"}, "review": {"status": status}}})


def native_gate(thread, turn, label):
    if label == "nativeChild":
        review(thread, turn, "shared-review", "inProgress")
        wait("abort-child-review")
        review(thread, turn, "shared-review", "aborted")
        wait("allow-nativeChild")
        assert not tool(thread, turn, "child-read", "read_file", {"path": "proof.txt"})["isError"]
        return
    review(thread, turn, "shared-review", "inProgress")
    if label == "nativeGate":
        listed = {row["name"]: row["annotations"] for row in rpc(routes[thread], "tools/list", {})["tools"]}
        assert listed["delegate_tasks"]["readOnlyHint"] is False
        assert listed["read_file"]["readOnlyHint"] is True
        review(thread, turn, "second-review", "inProgress")
        send({"id": "fixture-human-approval", "method": "item/commandExecution/requestApproval",
              "params": {"threadId": thread, "turnId": turn, "itemId": "human", "command": "fixture"}})
    wait("dispatch-" + label)
    child = {"nativeGate": "nativeChild", "nativeCancel": "discardedChild", "nativeDisconnect": "detachedChild"}[label]
    worker = threading.Thread(target=assignment, args=(thread, turn, child, "test"), daemon=True)
    worker.start()
    if label == "nativeGate":
        wait("deny-parent-review")
        review(thread, turn, "shared-review", "denied")
        wait("timeout-parent-review")
        review(thread, turn, "second-review", "timedOut")
    elif label == "nativeDisconnect":
        wait("lose-fixture-transport")
        os._exit(23)
    worker.join(45)


def execute(thread, turn, label):
    try:
        mark("started-" + label)
        if label in ("nativeGate", "nativeCancel", "nativeDisconnect", "nativeChild"):
            native_gate(thread, turn, label)
        elif label in ("order", "cancelParent"):
            wait("delegate-" + label)
            names = ("child1", "child2") if label == "order" else ("stop1", "stop2")
            workers = [threading.Thread(target=assignment, args=(thread, turn, n), daemon=True) for n in names]
            if label == "order":
                workers.append(threading.Thread(target=parent_read, args=(thread, turn), daemon=True))
            for worker in workers: worker.start()
            for worker in workers: worker.join(46)
            if stop[turn].is_set(): return
            assert all(not worker.is_alive() for worker in workers)
            if label == "order":
                proof = json.loads((root / "returned-parent-proof").read_text())
                assert not proof["isError"] and "proof from fixture p" in proof["content"][0]["text"]
                for n in names:
                    result = json.loads((root / ("returned-" + n)).read_text())
                    assert not result["isError"] and json.loads(result["content"][0]["text"])[0]["status"] == "completed"
                assert not tool(thread, turn, "deliver", "collaboration_request",
                                {"action":"deliver","number":1,"revision":2,"note":"Both children read proof.txt"})["isError"]
        elif label == "review":
            assert not tool(thread,turn,"read-delivery","collaboration_inbox",{"number":1,"delivery_version":1})["isError"]
            assert not tool(thread,turn,"sign","collaboration_request",{"action":"sign","number":1,"revision":3})["isError"]
        else:
            if label == "during":
                wait("sent-parent-proof")
                assert not tool(thread,turn,"holder-proof","read_file",{"path":"proof.txt"})["isError"]
                mark("holder-read")
            wait("allow-" + label)
            if label in ("child1", "child2"):
                assert not tool(thread,turn,"read","read_file",{"path":"proof.txt"})["isError"]
        if stop[turn].is_set(): return
        send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":{
            "type":"agentMessage","id":"answer-"+turn,"text":"Checked "+label}}})
        send({"method":"turn/completed","params":{"threadId":thread,"turn":{"id":turn,"status":"completed"}}})
    except Exception as exc:
        if not stop[turn].is_set():
            mark("protocol-failure", label + ": " + repr(exc))


mark("server-ready")
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req: continue
    if "method" not in req:
        if req["id"] == "fixture-human-approval":
            assert req["result"]["decision"] == "decline"
            mark("human-declined")
        continue
    method = req["method"]
    with (root / "methods.log").open("a", encoding="utf-8") as trace:
        print(method, file=trace)
    p = req.get("params", {})
    result = {}
    if method in ("thread/start","thread/resume"):
        cfg = p["config"]["mcp_servers.gamesprout_project"]
        assert cfg["supports_parallel_tool_calls"] is False
        thread = p.get("threadId", "thread-" + cfg["http_headers"]["X-GameSprout-Session"])
        routes[thread] = cfg
        box = {"workspace-write":"workspaceWrite","read-only":"readOnly","danger-full-access":"dangerFullAccess"}[p["sandbox"]]
        result = {"thread":{"id":thread,"turns":[]},"approvalPolicy":p["approvalPolicy"],
                  "approvalsReviewer":p["approvalsReviewer"],"sandbox":{"type":box,"networkAccess":False}}
    send({"id":req["id"],"result":result})
    if method == "turn/start":
        thread = p["threadId"]
        turn = "turn-" + str(next(numbers))
        turns[thread] = turn
        stop[turn] = threading.Event()
        send({"method":"turn/started","params":{"threadId":thread,"turn":{"id":turn,"status":"inProgress"}}})
        threading.Thread(target=execute,args=(thread,turn,classify(p["input"][0]["text"])),daemon=True).start()
    elif method == "turn/interrupt":
        thread = p["threadId"]
        turn = p["turnId"]
        assert turns[thread] == turn
        stop[turn].set()
        send({"method":"turn/completed","params":{"threadId":thread,"turn":{"id":turn,"status":"interrupted"}}})
