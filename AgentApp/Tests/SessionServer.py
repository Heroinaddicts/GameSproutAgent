"""Isolated stdio peer. Only the peer knows the saved native turns and their contents."""
import json
import os
from pathlib import Path
import sys
import traceback

ROOT = Path(os.environ["AGENT_FIXTURE_ROOT"])
CWD = ROOT / "project"
SKILL = CWD / "SKILL.md"
SAVED = ROOT / "native-turns"
AUDIT = ROOT / "rpc.jsonl"
PARENT, CHILD = "primary", "worker"


def sandbox(mode):
    if mode == "danger-full-access":
        return dict(type="dangerFullAccess")
    if mode == "workspace-write":
        return dict(type="workspaceWrite", writableRoots=[], networkAccess=False,
                    excludeTmpdirEnvVar=False, excludeSlashTmp=False)
    assert mode == "read-only"
    return dict(type="readOnly", networkAccess=False)


def audit(kind, **fields):
    with AUDIT.open("a", encoding="utf-8") as log:
        print(json.dumps(dict(kind=kind, **fields)), file=log)


def write(**message):
    print(json.dumps(message), flush=True)


def notify(method, **params):
    write(method=method, params=params)


def thread(key, loaded=True):
    child = key == CHILD
    spawn = {"subAgent": {"thread_spawn": {"parent_thread_id": PARENT, "depth": 1, "agent_path": None,
                                         "agent_nickname": "Worker", "agent_role": "inspect"}}}
    return dict(id=key, cwd=str(CWD), name=key, source=spawn if child else "vscode",
                parentThreadId=PARENT if child and loaded else None, canAcceptDirectInput=not child if loaded else None,
                status=dict(type="idle" if loaded else "notLoaded"), turns=[])


def provider_error(info):
    # Deliberately absent from both current and rotated model settings.
    return dict(message="provider echoed PRIVATE-FIXTURE-retired",
                additionalDetails="PRIVATE-FIXTURE-response", codexErrorInfo=info)


def turn(key, status):
    error = None
    if status == "failed":
        error = provider_error({"httpConnectionFailed": {"httpStatusCode": 401}})
    elif status == "interrupted":
        error = provider_error({"PRIVATE-FIXTURE-unknown": {"httpStatusCode": 999}})
    return dict(id=key, status=status, items=[], itemsView="notLoaded", error=error)


def items(key):
    if key == "child-turn":
        return [dict(id="answer", type="agentMessage", text="child-only")]
    user = dict(id="input", type="userMessage", content=[dict(type="text", text="input-" + key)])
    if key != "t1":
        return [user]
    return [user, dict(id="reason", type="reasoning", summary=["verified summary"]),
            dict(id="tool", type="commandExecution", command="fixture operation", status="completed",
                 aggregatedOutput="native result", exitCode=0),
            dict(id="answer", type="agentMessage", text="complete answer"),
            dict(id="spawn", type="subAgentActivity", agentThreadId=CHILD, agentPath="/root/worker", kind="started")]


def navigation():
    # Separate cold launch over the saved read-only selection. The two agents
    # intentionally have identical item IDs, but different commands and progress.
    nested = "grandchild"
    title = "2b6abf33-b7cd-489b-82ac-340b487fd448"
    visits = renames = deletes = preflight = 0
    tree_complete = started = False
    created = None
    deleting = None
    agents = (CHILD, nested)

    def entry(owner):
        if owner == PARENT:
            return dict(thread(owner), name=title, preview="input-t1")
        parent = PARENT if owner == CHILD else CHILD
        return dict(thread(owner), name=None, agentNickname=owner.upper(), source="subAgent",
                    parentThreadId=parent, canAcceptDirectInput=False,
                    status=dict(type="active" if visits == 1 else "idle"))

    def activity(owner, started):
        context = dict(threadId=owner, turnId="live-" + owner)
        if started:
            notify("turn/started", threadId=owner, turn=turn(context["turnId"], "inProgress"))
            for key in ("first", "second"):
                notify("item/started", **context, item=dict(id=key, type="commandExecution",
                       command=f"check {owner}-{key}", status="inProgress", cwd=str(CWD)))
            notify("item/agentMessage/delta", **context, itemId="progress", delta="working-" + owner)
        else:
            notify("turn/completed", threadId=owner, turn=turn(context["turnId"], "completed"))

    for raw in sys.stdin.buffer:
        request = json.loads(raw)
        method, params = request["method"], request.get("params", {})
        if method == "initialized":
            continue
        rpc, owner = request["id"], params.get("threadId")
        audit("navigation", method=method, owner=owner)
        if method == "initialize":
            result = {"userAgent": "navigation-fixture"}
        elif method == "skills/list":
            skills = []
            if deletes == 2:
                skills.append(dict(name="waiting" if deleting is not None else "settled",
                                   path=str(SKILL), description="barrier", enabled=True))
            result = dict(data=[dict(cwd=str(CWD), skills=skills)])
        elif method == "thread/list" and "ancestorThreadId" in params:
            discovery = params.get("sortKey") == "updated_at"
            expected = dict(ancestorThreadId=PARENT, limit=100)
            if discovery:
                expected["sortKey"] = "updated_at"
            else:
                assert renames == 2 and title in ("Renamed", "External update")
            if "cursor" in params:
                expected["cursor"] = "descendants"
            assert params == expected
            if deletes == 2:
                assert discovery
                write(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            if not params.get("cursor"):
                if not discovery:
                    preflight += 1
                    assert preflight <= 3
                result = dict(data=[entry(CHILD)], nextCursor="descendants")
            else:
                assert params["cursor"] == "descendants"
                if discovery and not tree_complete:
                    # A message can reach a grandchild before its parent edge is known.
                    item = dict(type="subAgentActivity", id="message-grandchild", kind="interacted",
                                agentThreadId=nested, agentPath="/root/worker/grandchild")
                    for event in ("item/started", "item/completed"):
                        notify(event, threadId=PARENT, turnId="t1", item=item)
                    audit("interaction", sender=PARENT, recipient=nested)
                rows = [entry(nested)]
                if not discovery and preflight == 1:
                    rows.append(dict(entry(nested), id="unlisted", status=dict(type="active", activeFlags=[])))
                audit("discovery" if discovery else "descendant-check", attempt=preflight)
                if discovery:
                    tree_complete = True
                result = dict(data=rows, nextCursor=None)
        elif method == "thread/list":
            assert Path(params["cwd"]) == CWD
            # Empty-preview agents are only visible through the ancestor query.
            result = dict(data=[entry(PARENT)], nextCursor=None)
            if deleting is not None:
                result["data"].extend([entry(CHILD), entry(nested)])
                write(id=deleting, result={})
                deleting = None
                for deleted in (nested, CHILD, PARENT):
                    notify("thread/deleted", threadId=deleted)
                # Return the in-flight pre-delete listing after all notifications.
                write(id=rpc, result=result)
                notify("skills/changed")
                continue
            if deletes == 2:
                result["data"] = []
        elif method == "thread/read":
            assert owner in (PARENT, CHILD, nested) and params["includeTurns"] is False
            if created and owner == PARENT:
                # The first accepted selection after creation must see both bindings on disk.
                saved = json.loads((ROOT / "profile/thread-selections.json").read_bytes())
                project = saved["threads"][PARENT]["projectId"]
                assert saved["threads"][created["id"]] == dict(projectId=project, profileId="other", readOnly=False)
                assert saved["selected"] == {project: created["id"]}
                audit("creation-bound")
                notify("thread/started", thread=created)  # Late notification cannot steal selection.
                notify("thread/deleted", threadId=created["id"])
                created = None
            result = dict(thread=entry(owner))
        elif method == "thread/start":
            assert started and visits == 1 and created is None and Path(params["cwd"]) == CWD
            assert params["sandbox"] == "workspace-write" and params["approvalPolicy"] == "on-request"
            provider = params["modelProvider"]
            assert params["config"]["model_providers"][provider]["base_url"] == "http://127.0.0.1:9/other"
            created = thread("new-thread")
            result = dict(thread=created, model=params["model"], modelProvider=provider,
                          sandbox=sandbox(params["sandbox"]), approvalPolicy=params["approvalPolicy"])
        elif method == "thread/resume":
            assert owner == PARENT and params["sandbox"] == "read-only" and params["approvalPolicy"] == "on-request"
            result = dict(thread=entry(owner), model=params["model"], modelProvider=params["modelProvider"],
                          sandbox=sandbox(params["sandbox"]), approvalPolicy=params["approvalPolicy"])
        elif method == "thread/turns/list":
            if owner == PARENT:
                visits += 1
                if visits == 2:
                    for agent in agents:
                        activity(agent, False)
            result = dict(data=[turn("t1" if owner == PARENT else "child-turn", "completed")], nextCursor=None)
        elif method == "thread/items/list":
            key = params["turnId"]
            assert (owner, key) in ((PARENT, "t1"), (CHILD, "child-turn"))
            result = dict(data=[dict(turnId=key, item=item) for item in items(key)], nextCursor=None)
        elif method == "thread/name/set":
            assert visits >= 2 and renames < 2
            assert params == dict(threadId=PARENT, name=("Rejected", "Renamed")[renames])
            renames += 1
            if renames == 1:
                write(id=rpc, error=dict(code=-32603, message="rename refused"))
                continue
            title = params["name"]
            write(id=rpc, result={})
            notify("thread/name/updated", threadId=PARENT, threadName=title)
            continue
        elif method == "thread/delete":
            assert params == dict(threadId=PARENT) and deletes < 2
            assert preflight == deletes + 2
            deletes += 1
            if deletes == 1:
                title = "External update"
                notify("thread/name/updated", threadId=PARENT, threadName=title)
                write(id=rpc, error=dict(code=-32603, message="delete refused"))
                continue
            deleting = rpc
            notify("skills/changed")
            continue
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)
        if visits == 1 and tree_complete and not started:
            started = True
            for agent in agents:
                activity(agent, True)


def serve():
    count = int(SAVED.read_text()) if SAVED.exists() else 0
    approvals = set()
    for raw in sys.stdin.buffer:
        request = json.loads(raw)
        method, rpc = request.get("method"), request.get("id")
        params = request.get("params", {})
        if not method:
            assert rpc in (7, "7") and rpc not in approvals
            assert request["result"] == {"decision": "accept" if rpc == 7 else "decline"}
            approvals.add(rpc)
            audit("decision", id=rpc)
            if len(approvals) == 2:
                for entry in items("t1")[2:]:
                    notify("item/completed", threadId=PARENT, turnId="t1", item=entry)
                notify("item/completed", threadId=PARENT, turnId="t1", item=items("t1")[3])
                notify("thread/tokenUsage/updated", threadId=PARENT, turnId="t1",
                       tokenUsage={"total": {"totalTokens": 912}, "last": {"totalTokens": 12}})
                notify("turn/completed", threadId=PARENT, turn=turn("t1", "completed"))
            continue
        owner = params.get("threadId")
        awaiting = count == 1 and len(approvals) < 2
        active = dict(type="active", activeFlags=["waitingOnApproval"])
        audit(method, owner=owner, cursor=params.get("cursor"), turn=params.get("turnId"),
              sandbox=params.get("sandbox"))
        assert "_projectId" not in params and "_profileId" not in params
        if method == "initialize":
            assert request["params"]["capabilities"]["experimentalApi"]
            write(id=rpc, result={"userAgent": "session-fixture"})
        elif method == "initialized":
            continue
        elif method == "skills/list":
            cwd = Path(params["cwds"][0])
            assert cwd in (CWD, ROOT / "unrelated")
            skill = dict(name="fixture", description="inspect", path=str(cwd / "SKILL.md"), enabled=True)
            write(id=rpc, result={"data": [dict(cwd=str(cwd), skills=[skill, dict(skill, enabled=False)],
                                               errors=[])]})
        elif method == "thread/list" and "ancestorThreadId" in params:
            assert params == dict(ancestorThreadId=PARENT, limit=100, sortKey="updated_at")
            write(id=rpc, result=dict(data=[thread(CHILD, False)] if count and not awaiting else [], nextCursor=None))
        elif method == "thread/list":
            cwd = Path(params["cwd"])
            assert cwd in (CWD, ROOT / "unrelated") and params["modelProviders"] == []
            assert {"vscode", "subAgent", "subAgentThreadSpawn"} <= set(params["sourceKinds"])
            if cwd != CWD:
                assert count == 1
                write(id=rpc, result=dict(data=[thread(PARENT, False)], nextCursor=None))
                continue
            foreign = dict(thread("unrelated"), cwd=str(ROOT / "unrelated"))
            if not count:
                write(id=rpc, result=dict(data=[foreign], nextCursor=None))
            elif not params.get("cursor"):
                write(id=rpc, result=dict(data=[foreign], nextCursor="threads-2"))
            else:
                assert params["cursor"] == "threads-2"
                root = thread(PARENT, False)
                if awaiting:
                    root["status"] = active
                write(id=rpc, result=dict(data=[root], nextCursor=None))
        elif method == "thread/read":
            assert params["includeTurns"] is False and owner in (PARENT, CHILD)
            native = thread(owner, False)
            if awaiting:
                assert owner == PARENT
                native["status"] = active
            write(id=rpc, result=dict(thread=native))
        elif method in ("thread/start", "thread/resume"):
            assert Path(params["cwd"]) == CWD and params["approvalPolicy"] == "on-request"
            provider = params["modelProvider"]
            assert params["model"] == "fixture-model"
            assert params["config"]["model_providers"][provider]["base_url"] == "http://127.0.0.1:9/chosen"
            effective, approval = params["sandbox"], params["approvalPolicy"]
            if method == "thread/start":
                assert count == 0 and params["sandbox"] == "read-only" and params["historyMode"] == "paginated"
            else:
                assert owner == PARENT and params["excludeTurns"]
                stage = ROOT / "phase"
                phase = stage.read_text(encoding="ascii")
                assert phase in ("fresh", "sandbox-mismatch", "approval-mismatch", "restore")
                expected = "read-only" if count == 1 or phase != "fresh" else "workspace-write"
                assert params["sandbox"] == expected, (count, expected, params["sandbox"])
                # Change only one returned policy per explicit selection. A
                # later reconnect must see the same saved thread unmodified.
                if phase == "sandbox-mismatch":
                    assert count == 3
                    effective = "workspace-write"
                    audit(phase, requested=params["sandbox"], effective=effective)
                    stage.write_text("approval-mismatch", encoding="ascii")
                elif phase == "approval-mismatch":
                    assert count == 3
                    approval = "never"
                    audit(phase, requested=params["approvalPolicy"], effective=approval)
                    stage.write_text("restore", encoding="ascii")
            native = thread(PARENT)
            if awaiting:
                native["status"] = active
            write(id=rpc, result=dict(thread=native, model=params["model"], modelProvider=provider,
                                      sandbox=sandbox(effective), approvalPolicy=approval))
            if method == "thread/start":
                notify("thread/started", thread=thread(PARENT))
        elif method == "thread/turns/list":
            assert params["sortDirection"] == "desc" and params["itemsView"] == "notLoaded"
            if owner == CHILD:
                write(id=rpc, result=dict(data=[turn("child-turn", "completed")], nextCursor=None))
                continue
            assert owner == PARENT
            rows = [turn("t1", "inProgress" if awaiting else "completed"),
                    turn("t2", "interrupted"), turn("t3", "failed")][:count][::-1]
            if params.get("cursor"):
                assert params["cursor"] == "older" and count == 3
                write(id=rpc, result=dict(data=rows[1:], nextCursor=None))
            else:
                write(id=rpc, result=dict(data=rows[:1], nextCursor="older" if len(rows) > 1 else None))
        elif method == "thread/items/list":
            key = params["turnId"]
            assert params["sortDirection"] == "asc" and owner == (CHILD if key == "child-turn" else PARENT)
            if owner == CHILD:
                # Live child activity overlaps its first history page. No direct
                # child input or additional turn/start is involved.
                live = "child-live"
                notify("turn/started", threadId=CHILD, turn=turn(live, "inProgress"))
                notify("error", threadId=CHILD, turnId=live, willRetry=True,
                       error=provider_error({"responseStreamDisconnected": {"httpStatusCode": 503}}))
                notify("item/completed", threadId=CHILD, turnId=live,
                       item=dict(id="failed-tool", type="mcpToolCall", tool="fixture", server="fixture",
                                 status="failed", arguments={"input": "keep-this-input"},
                                 error={"message": "PRIVATE-FIXTURE-tool"}))
                notify("error", threadId=CHILD, turnId=live, willRetry=False,
                       error=provider_error("unauthorized"))
                notify("turn/completed", threadId=CHILD,
                       turn=dict(turn(live, "failed"), error=provider_error("unauthorized")))
            rows = [dict(turnId=key, item=entry, startedAtMs=100, completedAtMs=110) for entry in items(key)]
            if awaiting:
                assert owner == PARENT and key == "t1"
                rows = rows[:2] + [dict(turnId=key, startedAtMs=120, item=dict(
                    id="tool", type="commandExecution", command="fixture operation",
                    status="inProgress", aggregatedOutput="partial"))]
                if params.get("cursor"):
                    audit("approval-history", owner=owner, turn=key)
            if params.get("cursor"):
                assert key == "t1" and params["cursor"] == "rest"
                write(id=rpc, result=dict(data=rows[2:], nextCursor=None))
            else:
                write(id=rpc, result=dict(data=rows[:2], nextCursor="rest" if len(rows) > 2 else None))
        elif method == "turn/start":
            count += 1
            assert owner == PARENT and count <= 3 and Path(params["cwd"]) == CWD
            key = f"t{count}"
            expected = [dict(type="text", text="input-" + key)]
            if count == 1:
                expected.append(dict(type="skill", name="fixture", path=str(SKILL)))
            assert params["input"] == expected
            assert params["sandboxPolicy"]["type"] == ["readOnly", "workspaceWrite", "dangerFullAccess"][count-1]
            assert params["approvalPolicy"] == ("never" if count == 3 else "on-request")
            SAVED.write_text(str(count))
            live = turn(key, "inProgress")
            write(id=rpc, result=dict(turn=live))
            notify("turn/started", threadId=owner, turn=live)
            notify("item/completed", threadId=owner, turnId=key, item=items(key)[0])
            if count == 1:
                notify("item/reasoning/summaryTextDelta", threadId=owner, turnId=key, itemId="reason", delta="verified ")
                notify("item/completed", threadId=owner, turnId=key, item=items(key)[1])
                notify("item/started", threadId=owner, turnId=key,
                       item=dict(type="commandExecution", id="tool", command="fixture operation", status="inProgress"))
                notify("item/commandExecution/outputDelta", threadId=owner, turnId=key, itemId="tool", delta="partial")
                notify("item/agentMessage/delta", threadId=owner, turnId=key, itemId="answer", delta="complete ")
                for request_id in (7, "7"):
                    write(id=request_id, method="item/commandExecution/requestApproval",
                          params=dict(threadId=owner, turnId=key, itemId="tool", command="fixture operation"))
            elif count == 3:
                write(id="abandoned", method="item/fileChange/requestApproval",
                      params=dict(threadId=owner, turnId=key, itemId="stale"))
                return  # Disconnect before any terminal notification.
        elif method == "turn/interrupt":
            assert count == 2 and owner == PARENT and params["turnId"] == "t2"
            write(id=rpc, result={})
            notify("turn/completed", threadId=PARENT, turn=turn("t2", "interrupted"))
        else:
            raise AssertionError(method)


if __name__ == "__main__":
    try:
        if (ROOT / "phase").read_text(encoding="ascii") == "navigation":
            navigation()
        else:
            serve()
    except Exception:
        (ROOT / "server-failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        raise
