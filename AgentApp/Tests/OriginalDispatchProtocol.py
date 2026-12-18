"""Offline app-server for CheckOriginalDispatch's opt-in publication probe."""
import hashlib
import json
import os
from pathlib import Path
import re
import sys

from NativeHistoryFixture import NativeHistory, PAGES
from NativeToolsFixture import host_state, local_shell, native_item


def require(condition):
    if not condition:
        raise ValueError("Publication probe invariant failed")


def send(**message):
    print(json.dumps(message, separators=(",", ":")), flush=True)


def refuse(identity):
    send(id=identity, error=dict(code=-32601, message="Operation outside offline publication probe"))


def serve():
    profile = Path(os.environ["AGENTAPP_DATA_DIR"])
    number = int(os.environ["AGENT_AUDIT_TICKET"])
    status = os.environ["AGENT_AUDIT_TURN_STATUS"]
    nonce = os.environ["AGENT_VERIFY_PUBLICATION"]
    logical = os.environ["AGENT_AUDIT_OUTPUT_PATH"]
    require(profile.is_absolute() and number > 0 and re.fullmatch("[0-9a-f]{32}", nonce))
    require(status in ("failed", "interrupted", "completed"))
    prefix, *parts = logical.split("/")
    require(prefix == "@output" and parts and parts[-1] == f"agentapp-probe-{nonce}.txt")
    require(all(p and not p.endswith((" ", ".")) and not re.search(r'[\\:*?"<>|\x00-\x1f]', p)
                for p in parts))
    require((profile / "probe-path").read_text(encoding="utf-8") == logical)
    content = f"AgentApp output check {nonce}\n"

    sessions = host_state(profile, "sessions.json")["sessions"]
    require(len(sessions) == 2)
    lead, = (s for s in sessions if not s["parentSessionId"])
    worker, = (s for s in sessions if s["parentSessionId"] == lead["id"])
    thread = worker["threadId"]
    require(worker["projectId"] == lead["projectId"] and worker["id"] != lead["id"])
    require(thread and lead["threadId"] and thread != lead["threadId"])
    project, = host_state(profile, "projects.json")["projects"]
    output = Path(project["outputDirectory"])
    require(project["id"] == worker["projectId"] and output.is_absolute())
    ledger = host_state(profile, "collaboration-dispatch.json")
    job, = ledger["jobs"]
    prior, = ledger["turns"]
    revision = prior["revision"]
    require(revision > 0 and prior["turn"] and prior["unfinished"] is False)
    for row in (prior, job):
        require((row["owner"], row["kind"], row["number"], row["revision"], row["turn"]) ==
                (worker["id"], "execute", number, revision, prior["turn"]))
    require(job["deliveryVersion"] == 0 and job.get("userStoppedTurn") != prior["turn"]
            and not job.get("admissionCancelled"))

    # Restore only the original turn identity and verified outcome, never its prompt or output.
    history = NativeHistory(profile)
    original = dict(id=prior["turn"], status=status, items=[])
    if status == "failed":
        original["error"] = dict(message="Previous execution failed.", codexErrorInfo="other")
    history.turns[thread] = [original]
    history.turns[lead["threadId"]] = []
    resumed = restored = False
    turn = dict(id="probe-" + nonce, status="inProgress", items=[])
    receipts = []
    pending = None
    started = False
    ready = "ready-" + nonce
    create = "create-" + nonce
    deliver = "deliver-" + nonce
    calls = {
        create: ("ticket_create_file", dict(path=logical, content=content)),
        deliver: ("collaboration_request", dict(action="deliver", number=number, revision=revision,
                                                paths=[logical], note="仅验证输出通路，不代表原任务已完成。")),
    }

    def issue(key):
        name, args = calls[key]
        send(id=key, method="item/tool/call",
             params=dict(threadId=thread, turnId=turn["id"], callId=key, tool=name, arguments=args))

    for line in sys.stdin:
        request = json.loads(line)
        if "id" not in request:
            continue
        identity = request["id"]
        method = request.get("method")
        if not method:
            require(pending is not None and identity == pending)
            if pending == ready:
                # The unknown-method reply proves the host consumed turn/started.
                require(request["error"]["code"] == -32601)
                pending = create
                issue(pending)
                continue
            result = request["result"]
            part, = result["contentItems"]
            require(result["success"] is True and part["type"] == "inputText")
            receipt = json.loads(part["text"])
            receipts.append(native_item(identity, *calls[identity], part["text"]))
            if pending == create:
                # Compare lexically. Only the host accesses the actual output directory.
                require(receipt["path"] == logical and Path(receipt["output_path"]) == output.joinpath(*parts))
                require(receipt["version"] == hashlib.sha256(content.encode()).hexdigest())
                pending = deliver
                issue(pending)
            else:
                require(pending == deliver and receipt["status"] == "delivered")
                require((receipt["number"], receipt["revision"], receipt["delivery_version"]) ==
                        (number, revision + 1, 1))
                pending = None
                turn["status"] = "completed"
                history.turns[thread].append(dict(turn, items=receipts))
                send(method="turn/completed", params=dict(threadId=thread, turn=turn))
            continue

        params = request.get("params") or {}
        target = params.get("threadId")
        if method == "initialize":
            result = {}
        elif method == "environment/info":
            result = dict(shell=local_shell("bash", "/fixture/bin/bash"), cwd=profile.as_uri())
        elif method == "config/read":
            result = dict(config={}, origins={})
        elif target not in history.turns:
            refuse(identity)
            continue
        elif method == "thread/queue/list":
            result = dict(data=[], nextCursor=None, manualStart=True)
        elif method in ("thread/resume", "thread/read"):
            snapshot = dict(id=target, status=dict(type="active" if target == thread and pending else "idle"))
            result = dict(thread=snapshot)
            if method == "thread/resume":
                snapshot["turns"] = history.turns[target]
                history.resume(params, snapshot)
                box = {"workspace-write": "workspaceWrite", "read-only": "readOnly",
                       "danger-full-access": "dangerFullAccess"}[params["sandbox"]]
                result.update(cwd=params["cwd"], approvalPolicy=params["approvalPolicy"],
                              approvalsReviewer=params["approvalsReviewer"], sandbox=dict(type=box, networkAccess=False))
                if box == "workspaceWrite":
                    result["sandbox"]["writableRoots"] = params["runtimeWorkspaceRoots"][1:]
                if target == thread:
                    resumed, restored = True, False
            else:
                require(params["includeTurns"] is False)
                snapshot["turns"] = []
        elif method in PAGES:
            result, finished = history.page(method, params)
            if target == thread and resumed and finished:
                restored = True
        elif method == "thread/settings/update":
            send(id=identity, result={})
            settings = {k: params[k] for k in ("cwd", "approvalPolicy", "approvalsReviewer", "sandboxPolicy")}
            send(method="thread/settings/updated", params=dict(threadId=target, threadSettings=settings))
            continue
        elif method == "thread/unsubscribe":
            result = dict(status="unsubscribed")
        elif method == "turn/start" and target == thread and restored and not started:
            require(params["input"] == [] and params["turnTrigger"] == params["toolOutput"]["name"]
                    == "gamesprout_collaboration_event")
            require(json.loads(params["additionalContext"]["gamesprout_session"]["value"])["id"] == worker["id"])
            event = json.loads(params["toolOutput"]["output"])
            expected = dict(kind="execute", number=number, revision=revision, delivery_version=0,
                            project=lead["projectId"], requester=lead["id"], responder=worker["id"],
                            resumed_from=prior["turn"])
            require(all(event[key] == value for key, value in expected.items()))
            # Also enforce one start across accidental fixture process restarts.
            (profile / ("probe-started-" + nonce)).touch(exist_ok=False)
            started = True
            pending = ready
            send(id=identity, result={})
            send(method="turn/started", params=dict(threadId=thread, turn=turn))
            send(id=ready, method="fixture/barrier", params={})
            continue
        elif method == "turn/interrupt" and target == thread and pending and params["turnId"] == turn["id"]:
            send(id=identity, result={})
            send(method="turn/completed", params=dict(threadId=thread, turn=dict(turn, status="interrupted")))
            return
        else:
            refuse(identity)
            continue
        send(id=identity, result=result)


if __name__ == "__main__":
    sys.stdin.reconfigure(encoding="utf-8")
    try:
        serve()
    except Exception:
        # Never forward copied session identifiers, tool responses or paths to diagnostics.
        sys.exit("Offline publication probe refused the request or receipt.")
