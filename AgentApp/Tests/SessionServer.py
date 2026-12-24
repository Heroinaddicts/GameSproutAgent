"""Isolated stdio peer. Only the peer knows the saved native turns and their contents."""
import hashlib
import json
import os
from pathlib import Path
import sys
import traceback
import uuid

from DesktopFixture import handle_project, project_id

ROOT = Path(os.environ["AGENT_FIXTURE_ROOT"])
CWD = ROOT / "project"
OTHER = ROOT / "unrelated"
SKILL = CWD / "SKILL.md"
SAVED = ROOT / "native-turns"
BINDING = ROOT / "native-binding.json"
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


def recovery_path(owner):
    key = hashlib.sha256(owner.encode("utf-8")).hexdigest()
    return ROOT / "profile" / f"input-recovery-{key}.json"


def recovery(owner):
    data = json.loads(recovery_path(owner).read_bytes())
    assert data["version"] == 1 and data["threadId"] == owner
    return data["record"]


def submission(params, key):
    assert set(params) == {"threadId", "clientUserMessageId", "input"}
    client = params["clientUserMessageId"]
    assert uuid.UUID(client).version == 4
    record = recovery(params["threadId"])
    assert record["state"] == "submission" and record["input"] == params["input"]
    assert record["clientUserMessageId"] == client and not {"turnId", "queuedSubmissionId"} & record.keys()
    return dict(id=key, clientUserMessageId=client, input=params["input"])


def consume(rpc, params, key):
    entry = submission(params, "auto-" + key)
    live = dict(turn(key, "inProgress"), clientTurnId=entry["id"])
    write(id=rpc, result=dict(queuedSubmission=entry))
    notify("turn/started", threadId=params["threadId"], turn=live)
    notify("item/completed", threadId=params["threadId"], turnId=key,
           item=dict(items(key)[0], content=entry["input"], clientId=entry["clientUserMessageId"]))


def settings_updated(owner, approval, policy, plan, model="fixture-model", *, reviewer="user", profile=None):
    if policy.get("type") == "workspaceWrite":
        policy = {**sandbox("workspace-write"), **policy}
    notify("thread/settings/updated", threadId=owner, threadSettings=dict(
        cwd=str(CWD), disabledPluginIds=[], environments=None, approvalPolicy=approval,
        approvalsReviewer=reviewer, sandboxPolicy=policy, activePermissionProfile=profile,
        model=model, modelProvider=thread(owner)["modelProvider"], serviceTier=None,
        effort=None, summary=None, collaborationMode=plan, multiAgentMode="explicitRequestOnly",
        personality=None))


def thread(key, loaded=True):
    child = key == CHILD
    binding = json.loads(BINDING.read_bytes()) if BINDING.exists() else {}
    spawn = {"subAgent": {"thread_spawn": {"parent_thread_id": PARENT, "depth": 1, "agent_path": None,
                                         "agent_nickname": "Worker", "agent_role": "inspect"}}}
    return dict(id=key, cwd=str(CWD), name=key, source=spawn if child else "vscode",
                ephemeral=False, attachedToThreadId=None, forkedFromId=None,
                projectId=binding.get("projectId"), modelProvider=binding.get("modelProvider", "foreign"),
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
    if key == "t1":
        user["content"].append(dict(type="skill", name="fixture", path=str(SKILL)))
    if key == "t2":
        return [user, dict(id="steered", type="userMessage", content=[
            dict(type="text", text="adjust-t2"), dict(type="skill", name="fixture", path=str(SKILL))])]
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
        if handle_project(ROOT, request, write):
            continue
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
            if params.get("archived"):
                assert not discovery and preflight in (2, 3)
                assert params == dict(expected, archived=True)
                audit("archived-check", attempt=preflight)
                write(id=rpc, result=dict(data=[], nextCursor=None))
                continue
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
            assert params["projectId"] == project_id(ROOT, CWD) and Path(params["cwd"]) == CWD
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
                # Project/provider are native. The desktop stores only view preferences.
                saved = json.loads((ROOT / "profile/thread-preferences.json").read_bytes())
                assert saved == dict(version=1, readOnly=[PARENT], namedEmpty=[],
                                     selected={created["projectId"]: created["id"]})
                audit("creation-bound")
                notify("thread/started", thread=created)  # Late notification cannot steal selection.
                notify("thread/deleted", threadId=created["id"])
                created = None
            result = dict(thread=entry(owner))
        elif method == "thread/start":
            assert started and visits == 1 and created is None and Path(params["cwd"]) == CWD
            assert params["projectId"] == project_id(ROOT, CWD)
            assert params["sandbox"] == "workspace-write" and params["approvalPolicy"] == "on-request"
            provider = params["modelProvider"]
            assert params["config"]["model_providers"][provider]["base_url"] == "http://127.0.0.1:9/other"
            created = dict(thread("new-thread"), modelProvider=provider)
            result = dict(thread=created, model=params["model"], modelProvider=provider,
                          approvalsReviewer="user", sandbox=sandbox(params["sandbox"]), approvalPolicy=params["approvalPolicy"])
        elif method == "thread/resume":
            assert owner == PARENT and params["sandbox"] == "read-only" and params["approvalPolicy"] == "on-request"
            assert "projectId" not in params and params["modelProvider"] == entry(owner)["modelProvider"]
            result = dict(thread=entry(owner), model=params["model"], modelProvider=params["modelProvider"],
                          approvalsReviewer="user", sandbox=sandbox(params["sandbox"]), approvalPolicy=params["approvalPolicy"])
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


def history():
    """Independent native roots in the same saved project, after the deletion test."""
    source, spare, fork = "source", "spare", "branch"
    project = project_id(ROOT, CWD)
    names = {source: "Needle notes", spare: "Reference", fork: "Forked notes", "outside": "Foreign"}
    archived = branched = compacted = False
    goal_checks = 0

    def entry(key):
        row = dict(thread(key), name=names[key], preview=names[key])
        if key == "outside":
            row["projectId"] = project_id(ROOT, OTHER)  # Same cwd, foreign assignment.
        if key == fork:
            row["forkedFromId"] = source
        return row

    for raw in sys.stdin.buffer:
        req = json.loads(raw)
        if req.get("method") == "thread/goal/get" and req["params"]["threadId"] == spare and goal_checks < 3:
            # This root has never been selected. The same final check is
            # required for both archive and delete, with no implicit resume.
            assert compacted and not archived and req["params"] == dict(threadId=spare)
            goal_checks += 1
            audit("archive-goal", attempt=goal_checks)
            goal = dict(threadId=spare, objective="pending", status="active", tokenBudget=None,
                        tokensUsed=0, timeUsedSeconds=0, createdAt=1, updatedAt=1)
            write(id=req["id"], result=[dict(goal=goal), {}, dict(goal=None)][goal_checks - 1])
            continue
        if handle_project(ROOT, req, write) or req.get("method") == "initialized":
            continue
        method, params, rpc = req["method"], req.get("params", {}), req["id"]
        owner = params.get("threadId")
        audit("history", method=method, owner=owner)
        if method == "initialize":
            result = dict(userAgent="history-fixture")
        elif method == "skills/list":
            result = dict(data=[])
        elif method == "thread/list" and "ancestorThreadId" in params:
            assert params["ancestorThreadId"] in (source, spare, fork)
            if params.get("archived"):
                assert params == dict(ancestorThreadId=spare, limit=100, archived=True)
                audit("archive-preflight")
            result = dict(data=[], nextCursor=None)
        elif method == "thread/list":
            assert params["projectId"] == project and Path(params["cwd"]) == CWD
            if params.get("searchTerm"):
                assert params["searchTerm"] == "Needle" and not params.get("archived")
                audit("searched")
                rows = [entry(source), entry("outside")]
            elif params.get("archived"):
                selected = params.get("includedThreadIds")
                assert selected in (None, ["outside"], [spare])
                audit("archived-list", selected=selected)
                rows = [entry(key) for key in (selected or [spare, "outside"]) if key != spare or archived]
            else:
                rows = [entry(source), entry("outside")]
                if not archived:
                    rows.append(entry(spare))
                if branched:
                    rows.append(entry(fork))
            result = dict(data=rows, nextCursor=None)
        elif method == "thread/read":
            assert not params["includeTurns"]
            result = dict(thread=entry(owner))
        elif method in ("thread/resume", "thread/fork"):
            assert owner in (source, spare, fork) and "projectId" not in params
            assert not {"_projectId", "_profileId"} & params.keys()
            assert params["modelProvider"] == entry(owner)["modelProvider"] and params["model"] == "fixture-model"
            assert params["approvalPolicy"] == "on-request" and params["sandbox"] in ("read-only", "workspace-write")
            if method == "thread/fork":
                assert owner == source and not branched and not params.get("ephemeral") and not params.get("path")
                assert params["excludeTurns"] and Path(params["cwd"]) == CWD
                assert not params.get("attachToSource") and "dynamicTools" not in params
                branched = True
                owner = fork
            if owner == fork:
                assert params["sandbox"] == "read-only"
            result = dict(thread=entry(owner), model=params["model"], modelProvider=params["modelProvider"],
                          approvalsReviewer="user", sandbox=sandbox(params["sandbox"]), approvalPolicy=params["approvalPolicy"], cwd=str(CWD))
            if method == "thread/fork":
                write(id=rpc, result=result)
                notify("thread/started", thread=entry(fork))
                continue
        elif method == "thread/turns/list":
            rows = [turn("original", "completed")]
            if compacted and owner != spare:
                rows.insert(0, turn("compact", "completed"))
            result = dict(data=rows, nextCursor=None)
        elif method == "thread/items/list":
            key = params["turnId"]
            item = (dict(type="contextCompaction", id="summary") if key == "compact" else
                    dict(type="userMessage", id="opening", content=[dict(type="text", text=names[source])]))
            result = dict(data=[dict(turnId=key, item=item)], nextCursor=None)
        elif method == "thread/compact/start":
            assert params == dict(threadId=source) and not compacted
            compacted = True
            write(id=rpc, result={})
            notify("turn/started", threadId=owner, turn=turn("compact", "inProgress"))
            notify("item/completed", threadId=owner, turnId="compact", item=dict(type="contextCompaction", id="summary"))
            notify("turn/completed", threadId=owner, turn=turn("compact", "completed"))
            continue
        elif method in ("thread/archive", "thread/unarchive"):
            assert goal_checks == 3
            assert params == dict(threadId=spare) and archived == (method == "thread/unarchive")
            archived = not archived
            notify("thread/archived" if archived else "thread/unarchived", threadId=spare)
            result = {} if archived else dict(thread=entry(spare))
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)


def collaboration(reconnected):
    """Active native goal on cold history; no resume until the user asks."""
    goal = dict(threadId=PARENT, objective="saved" if not reconnected else "accepted-before-disconnect",
                status="active", tokenBudget=160, tokensUsed=23, timeUsedSeconds=4, createdAt=1, updatedAt=2)
    opened = trusted = history = False
    reads = writes = hooks = boards = 0
    pending_activation = pending_read = pending_refresh = None
    digest = "sha256:" + "b" * 64
    private = "PRIVATE-FIXTURE-hook"

    def changed(status):
        goal.update(status=status, updatedAt=goal["updatedAt"] + 1)
        notify("thread/goal/updated", threadId=PARENT, turnId=None, goal=goal)

    for raw in sys.stdin.buffer:
        request = json.loads(raw)
        method, params = request["method"], request.get("params") or {}
        if method == "initialized":
            continue
        rpc = request["id"]
        owner = params.get("threadId")
        if owner == CHILD:
            assert pending_read is not None and opened and writes == 4
            if method == "thread/read":
                write(id=rpc, result=dict(thread=thread(CHILD)))
            else:
                assert method == "thread/turns/list"
                audit("collab", request="switched")
                write(id=pending_read, error=dict(code=-32603, message=private))
                pending_read = None
                write(id=rpc, result=dict(data=[], nextCursor=None))
            continue
        if owner is not None:
            assert owner == PARENT
        if method == "thread/goal/get":
            assert params == dict(threadId=PARENT)
            reads += 1
            if opened and reads == 3:
                pending_refresh = rpc
                continue
            elif opened and reads == 5:
                old = goal.copy()
                notify("turn/completed", threadId=PARENT, turn=turn("stale-stop", "completed"))
                goal["objective"] = "revised"
                changed("active")
                notify("turn/started", threadId=PARENT, turn=turn("switch-stop", "inProgress"))
                result = dict(goal=old)
            elif opened and reads == 6:
                pending_read = rpc
                continue
            else:
                result = dict(goal=goal)
        elif method == "thread/readState/update":
            assert pending_refresh is not None and params == dict(
                threadId=PARENT, operation=dict(type="read"), expectedRevision="unseen")
            old = goal.copy()
            for state in ("usageLimited", "budgetLimited", "complete", "blocked"):
                changed(state)
            notify("thread/goal/cleared", threadId=CHILD)
            write(id=pending_refresh, result=dict(goal=old))
            pending_refresh = None
            result = dict(readState=dict(revision="seen", firstUnread=None))
        elif method == "thread/queue/list" and writes == 5:
            assert owner == PARENT and not reconnected
            result = dict(data=[dict(id="kept", clientUserMessageId="kept-client",
                                    input=[dict(type="text", text="unchanged")])],
                          manualStart=False, nextCursor=None)
        elif method == "config/batchWrite" and any(e["keyPath"] == "hooks.state" for e in params["edits"]):
            assert not trusted and hooks == 3
            assert params == dict(edits=[dict(keyPath="hooks.state", mergeStrategy="upsert",
                                              value={private: {"trusted_hash": digest}})], reloadUserConfig=True)
            trusted = True
            result = dict(status="ok", filePath=str(ROOT / "config.toml"), version="2", overriddenMetadata=None)
            audit("collab", request="trust")
        elif handle_project(ROOT, request, write):
            continue
        elif method == "initialize":
            result = dict(userAgent="goal-fixture")
        elif method == "skills/list":
            result = dict(data=[])
        elif method == "thread/list":
            rows = [thread(CHILD)] if "ancestorThreadId" in params else [thread(PARENT, False)]
            result = dict(data=rows, nextCursor=None)
        elif method == "thread/read":
            result = dict(thread=thread(PARENT, opened))
        elif method == "thread/turns/list":
            assert reads >= 1 and (not opened or reads == 7)
            result = dict(data=[] if opened else [turn("past", "completed")], nextCursor=None)
        elif method == "thread/items/list":
            assert not opened and params["turnId"] == "past"
            history = True
            item = dict(type="hookPrompt", id="context", fragments=[dict(hookRunId=private, text=private)])
            result = dict(data=[dict(turnId="past", item=item, completedAtMs=10)], nextCursor=None)
            audit("collab", request="cold" if not reconnected else "reconnected")
        elif method == "thread/resume":
            assert not reconnected and history and not opened and reads == 2
            assert params["sandbox"] == "read-only" and "initialTurnsPage" not in params
            opened = True
            notify("thread/readState/changed", threadId=PARENT,
                   readState=dict(revision="unseen", firstUnread=dict(type="threadStart")))
            result = dict(thread=thread(PARENT), model=params["model"], modelProvider=params["modelProvider"],
                          approvalsReviewer="user", sandbox=sandbox("read-only"), approvalPolicy="on-request")
            audit("collab", request="explicit")
        elif method == "hooks/list":
            assert opened and params == dict(threadId=PARENT)
            hooks += 1
            if hooks == 1:
                # The native handler id and start second may both repeat.
                for status in ("blocked", "completed"):
                    run = dict(id=private, eventName="stop", handlerType="command", source="project",
                               executionMode="sync", scope="turn", sourcePath=private, startedAt=3,
                               status="running", statusMessage=private, entries=[])
                    notify("hook/started", threadId=PARENT, turnId="past", run=run)
                    run.update(status=status, completedAt=4, durationMs=112, entries=[dict(kind="context", text=private)])
                    notify("hook/completed", threadId=PARENT, turnId="past", run=run)
            row = dict(key=private, handlerType="command", command=private, source="project", eventName="stop",
                       enabled=True, isManaged=False, currentHash=digest, trustStatus="trusted" if trusted else "modified")
            result = dict(data=[dict(cwd=str(CWD), hooks=[row], warnings=[private], errors=[])])
        elif method == "thread/messageBoard/read":
            assert opened and trusted and params == dict(threadId=PARENT, operation="get_channels", arguments={})
            boards += 1
            if boards == 2:
                assert pending_activation is not None and writes == 1
                write(id=pending_activation, result=dict(goal=goal))
                pending_activation = None
            elif boards == 3:
                assert writes == 4 and reads == 4
                notify("turn/started", threadId=PARENT, turn=turn("stale-stop", "inProgress"))
            result = dict(result=dict(results=[{"channel_name": "release"}], n_returned=1, has_more=False, next_cursor=None))
            audit("collab", request="board")
        elif method == "thread/goal/set":
            writes += 1
            assert opened and params["origin"] == "user" and not reconnected
            audit("collab", request="set-" + str(writes))
            if writes == 1:
                assert goal["status"] == "blocked" and params == dict(threadId=PARENT, origin="user", status="active")
                goal.update(status="active", updatedAt=9)
                pending_activation = rpc
                notify("turn/started", threadId=PARENT, turn=turn("goal-turn", "inProgress"))
                continue
            if writes in (2, 5):
                assert pending_activation is None and params == dict(threadId=PARENT, origin="user", status="paused")
                if writes == 5:
                    assert reads == 6 and pending_read is None and goal["objective"] == "revised"
                changed("paused")
                result = dict(goal=goal)
            elif writes == 3:
                assert params == dict(threadId=PARENT, origin="user", status="active")
                changed("active")
                write(id=rpc, result=dict(goal=goal))
                notify("turn/started", threadId=PARENT, turn=turn("pause-error", "inProgress"))
                continue
            elif writes == 4:
                assert params == dict(threadId=PARENT, origin="user", status="paused")
                write(id=rpc, error=dict(code=-32603, message=private))
                continue
            else:
                assert writes == 6 and params == dict(threadId=PARENT, origin="user", status="active",
                                                     objective="accepted-before-disconnect", tokenBudget=160)
                (ROOT / "phase").write_text("goal-reconnect", encoding="ascii")
                return
        elif method == "turn/interrupt":
            key, state = {2: ("goal-turn", "paused"), 4: ("pause-error", "active"), 5: ("switch-stop", "paused")}[writes]
            assert goal["status"] == state and params == dict(threadId=PARENT, turnId=key)
            audit("collab", request="interrupt")
            notify("turn/completed", threadId=PARENT, turn=turn(key, "interrupted"))
            if writes == 5:
                notify("thread/name/updated", threadId=PARENT, threadName="stop-finished")
            result = {}
        elif method == "thread/goal/clear":
            assert params == dict(threadId=PARENT, origin="user") and goal["status"] == "paused" and reads == 7
            notify("thread/goal/cleared", threadId=PARENT)
            result = dict(cleared=True)
            audit("collab", request="clear")
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)


def switching():
    """Live empty threads and the native queue that survives interruption."""
    project = project_id(ROOT, CWD)
    waiting, first, second = "waiting", "draft-a", "draft-b"
    pending = {waiting: [dict(id="leftover", clientUserMessageId="prior",
                              input=[dict(type="text", text="not dispatched")])], first: [], second: []}
    access = {}
    interrupted = False
    late_steer = None
    for raw in sys.stdin.buffer:
        req = json.loads(raw)
        method = req["method"]
        if method == "initialized" or (method != "thread/queue/list" and handle_project(ROOT, req, write)):
            continue
        params, rpc = req.get("params", {}), req["id"]
        owner = params.get("threadId")
        audit("switching", method=method, owner=owner)
        if method == "initialize":
            result = dict(userAgent="switching-fixture")
        elif method == "skills/list":
            result = dict(data=[])
        elif method == "thread/list" and "ancestorThreadId" in params:
            assert params["ancestorThreadId"] == waiting
            result = dict(data=[], nextCursor=None)
        elif method == "thread/list":
            assert params["projectId"] == project
            result = dict(data=[thread(waiting), dict(thread("unbound"), projectId=None)], nextCursor=None)
        elif method == "thread/read":
            assert owner in pending and params["includeTurns"] is False
            row = thread(owner)
            if owner in access and not interrupted:
                row.update(projectId=None, name=None, preview="", path=None)
            result = dict(thread=row)
        elif method == "thread/start":
            key, mode = [(first, "read-only"), (second, "workspace-write")][len(access)]
            assert params["projectId"] == project and Path(params["cwd"]) == CWD
            assert params["sandbox"] == mode and params["approvalPolicy"] == "on-request"
            assert params["modelProvider"] == thread(key)["modelProvider"] and params["model"] == "fixture-model"
            access[key] = mode
            result = dict(thread=dict(thread(key), name=None, path=None, preview=""), model=params["model"],
                          modelProvider=params["modelProvider"], approvalsReviewer="user", sandbox=sandbox(mode), approvalPolicy="on-request")
        elif method == "thread/queue/list":
            assert owner in pending and not params.get("cursor")
            if owner == second and interrupted and late_steer is not None:
                # Only acknowledge the previous thread after the switch.
                write(id=late_steer, result=dict(turnId="active"))
                late_steer = None
            result = dict(data=pending[owner], nextCursor=None, manualStart=False)
        elif method == "thread/turns/list":
            assert owner in (waiting, first)
            result = dict(data=[turn("active", "interrupted")] if owner == first else [], nextCursor=None)
        elif method == "thread/items/list":
            assert owner == first and params["turnId"] == "active"
            result = dict(data=[dict(turnId="active", item=items("active")[0])], nextCursor=None)
        elif method == "thread/settings/update":
            assert owner == first and set(params) == {"threadId", "sandboxPolicy", "approvalPolicy"}
            assert not interrupted and not pending[first], "changed policy under queued input"
            assert access[first] == "read-only" and params["sandboxPolicy"] == sandbox("danger-full-access")
            assert params["approvalPolicy"] == "never"
            access[first] = "danger-full-access"
            settings_updated(owner, "never", sandbox(access[first]), dict(mode="default", settings=dict(
                model="fixture-model", reasoning_effort=None, developer_instructions=None)))
            write(id=rpc, result={})
            continue
        elif method == "thread/queue/add" and params["input"] == items("race")[0]["content"]:
            assert owner == second and interrupted and access[owner] == "workspace-write"
            consume(rpc, params, "race")
            continue
        elif method == "thread/queue/add" and params["input"] == items("active")[0]["content"]:
            assert owner == first and access[owner] == "danger-full-access" and not interrupted
            consume(rpc, params, "active")
            continue
        elif method == "thread/queue/add":
            assert owner == (second if interrupted else first) and not pending[owner]
            assert params["input"] == [dict(type="text", text="for race only" if interrupted else "after interrupt")]
            queued = submission(params, "moving" if interrupted else "held")
            pending[owner].append(queued)
            notify("thread/queue/changed", threadId=owner)
            result = dict(queuedSubmission=queued)
        elif method == "turn/steer":
            assert owner == first and not interrupted and late_steer is None and pending[first]
            client = params["clientUserMessageId"]
            assert client and client != pending[first][0]["clientUserMessageId"]
            assert params == dict(threadId=first, expectedTurnId="active", clientUserMessageId=client,
                                  input=[dict(type="text", text="before switch")])
            late_steer = rpc
            notify("item/completed", threadId=owner, turnId="active",
                   item=dict(id="direct-live", type="userMessage", clientId=client, content=params["input"]))
            continue
        elif method == "turn/interrupt":
            assert owner == first and pending[first] and not interrupted and params["turnId"] == "active"
            assert late_steer is not None
            interrupted = True
            write(id=rpc, result={})
            notify("turn/completed", threadId=owner, turn=turn("active", "interrupted"))
            continue
        elif method == "thread/queue/delete":
            assert owner in ((first, second) if interrupted else (waiting,))
            assert params == dict(threadId=owner, queuedSubmissionId=pending[owner][0]["id"])
            pending[owner].clear()
            if owner == second:
                # The delete succeeds, but a different native turn has already
                # started when its response reaches the client.
                notify("turn/completed", threadId=owner, turn=turn("race", "completed"))
                notify("turn/started", threadId=owner, turn=turn("successor", "inProgress"))
                notify("item/completed", threadId=owner, turnId="successor", item=items("successor")[0])
            notify("thread/queue/changed", threadId=owner)
            result = dict(deleted=True)
        else:
            # The loaded unknown queue and the failed downgrade both prohibit
            # resume: it would dispatch before the next same-thread request.
            raise AssertionError(method)
        write(id=rpc, result=result)


def transfer_check(phase):
    """Exercise both steer origins and lose responses at the protocol boundary."""
    direct = phase == "transfer-direct"
    pending = direct or phase in ("transfer-changed", "transfer-delete", "transfer-steer", "transfer-accepted", "transfer-ended")
    queue_rpc = None
    clients = set()
    parts = [dict(type="text", text="  keep exact text\n", text_elements=[]),
             dict(type="skill", name="fixture", path=str(SKILL))]
    entry = dict(id="picked", clientUserMessageId="original", input=parts)
    page = 0
    deleted = False
    accepted = False
    resumed = False
    checked = 0
    for raw in sys.stdin.buffer:
        req = json.loads(raw)
        method = req["method"]
        if method == "initialized" or (method != "thread/queue/list" and handle_project(ROOT, req, write)):
            continue
        params, rpc = req.get("params", {}), req["id"]
        owner = params.get("threadId")
        if owner is not None:
            assert owner == PARENT
        if method == "initialize":
            result = dict(userAgent="transfer-fixture")
        elif method == "skills/list":
            if accepted and phase == "transfer-accepted":
                audit(phase, action="disconnect")
                return
            skill = dict(name="fixture", path=str(SKILL), enabled=True, description="transfer")
            result = dict(data=[dict(cwd=str(CWD), skills=[skill])])
        elif method == "thread/list" and "ancestorThreadId" in params:
            assert params["ancestorThreadId"] == PARENT
            result = dict(data=[], nextCursor=None)
        elif method == "thread/list":
            assert params["projectId"] == project_id(ROOT, CWD)
            result = dict(data=[thread(PARENT, False)], nextCursor=None)
        elif method == "thread/read":
            result = dict(thread=thread(PARENT, False))
        elif method == "thread/queue/list" and not resumed and phase != "transfer-submit-queued":
            # The steer cases enqueue work during the live "guide" turn.
            # The cold, unstarted queue is covered by transfer-submit-queued.
            assert not checked and not params.get("cursor")
            checked += 1
            result = dict(data=[], manualStart=False, nextCursor=None)
        elif method == "thread/turns/list" and phase == "transfer-submit-queued":
            assert not resumed and checked == 1
            result = dict(data=[turn("guide", "completed")], nextCursor=None)
        elif method == "thread/resume":
            assert params["sandbox"] == "read-only" and params["approvalPolicy"] == "on-request"
            assert not resumed
            resumed = True
            result = dict(thread=thread(PARENT), model=params["model"], modelProvider=params["modelProvider"],
                          approvalsReviewer="user", sandbox=sandbox("read-only"), approvalPolicy="on-request")
            if phase == "transfer-submit-queued":
                assert checked == 2 and "initialTurnsPage" not in params
            else:
                assert checked == 1
                assert params["initialTurnsPage"] == dict(limit=12, sortDirection="desc", itemsView="notLoaded")
                result["initialTurnsPage"] = dict(data=[turn("guide", "inProgress" if pending else "completed")], nextCursor=None)
        elif method == "thread/queue/add":
            assert phase == "transfer-submit"
            entry = submission(params, "submitted")
            assert entry["input"] == [dict(type="text", text=parts[0]["text"]), parts[1]]
            (ROOT / "last-submit-id").write_text(entry["clientUserMessageId"], encoding="ascii")
            audit(phase, action=method)
            return
        elif method == "thread/items/list":
            assert params["turnId"] == "guide"
            # Neither matching text under a different identity nor a matching
            # identity with a changed skill constitutes delivery.
            rows = [dict(id="other", type="userMessage", clientId="different", content=parts),
                    dict(id="edited", type="userMessage", clientId="original", content=parts[:1])]
            if phase in ("transfer-receipt", "transfer-direct-receipt", "transfer-submit-receipt", "transfer-scope", "transfer-isolate"):
                client = "original"
                if phase in ("transfer-submit-receipt", "transfer-scope", "transfer-isolate"):
                    client = (ROOT / "last-submit-id").read_text(encoding="ascii")
                if phase == "transfer-direct-receipt":
                    client = (ROOT / "last-direct-id").read_text(encoding="ascii")
                rows.append(dict(id="delivered", type="userMessage", clientId=client,
                                 content=[dict(type="text", text=parts[0]["text"]), parts[1]]))
            result = dict(data=[dict(turnId="guide", item=row) for row in rows], nextCursor=None)
        elif direct and method == "thread/queue/list":
            # The initial queue snapshot is outstanding. A direct steer
            # must not require it or ask for another queue operation.
            assert queue_rpc is None and not clients
            queue_rpc = rpc
            continue
        elif direct and method == "turn/steer":
            index = len(clients)
            client = params["clientUserMessageId"]
            assert str(uuid.UUID(client)) == client and client not in clients and queue_rpc is not None
            clients.add(client)
            text = ("  immediate\n", "decline", "reply first", parts[0]["text"])[index]
            content = [dict(type="text", text=text)]
            if index in (0, 3):
                content.append(parts[1])
            assert params == dict(threadId=PARENT, expectedTurnId="guide", clientUserMessageId=client, input=content)
            record = recovery(PARENT)
            assert record["state"] == "direct" and "queuedSubmissionId" not in record
            assert record["turnId"] == "guide" and record["input"] == content and record["clientUserMessageId"] == client
            audit(phase, action=method, state=index)
            event = dict(threadId=owner, turnId="guide", item=dict(
                id="direct-" + str(index), type="userMessage", clientId=client,
                content=[dict(content[0], text_elements=[]), *content[1:]]))
            if index == 0:
                notify("item/completed", **event)
                write(id=rpc, result=dict(turnId="guide"))
                write(id=queue_rpc, result=dict(data=[], manualStart=False, nextCursor=None))
            elif index == 1:
                write(id=rpc, error=dict(code=-32602, message="PRIVATE-FIXTURE-declined",
                                         data=provider_error({"activeTurnNotSteerable": {}})))
            elif index == 2:
                write(id=rpc, result=dict(turnId="guide"))
                notify("item/completed", **event)
            else:
                (ROOT / "last-direct-id").write_text(client, encoding="ascii")
                (ROOT / "direct-crash.json").write_bytes(recovery_path(PARENT).read_bytes())
                (ROOT / "phase").write_text("transfer-direct-receipt", encoding="ascii")
                notify("item/completed", **dict(event, threadId=CHILD))
                notify("item/completed", **dict(event, turnId="different-turn"))
                return
            continue
        elif method == "thread/queue/list":
            if phase == "transfer-submit-queued":
                if not resumed:
                    checked += 1
                client = (ROOT / "last-submit-id").read_text(encoding="ascii")
                result = dict(data=[dict(id="submitted", clientUserMessageId=client, input=parts)],
                              manualStart=False, nextCursor=None)
            elif not pending or deleted:
                result = dict(data=[], manualStart=False, nextCursor=None)
            elif not params.get("cursor"):
                page += 1
                head = dict(id="different", clientUserMessageId="unrelated", input=parts)
                if phase == "transfer-changed":
                    image = "first.png" if page < 3 else "replacement.png"
                    head["input"] = [dict(type="text", text="same"), dict(type="localImage", path=str(CWD / image))]
                    head["responsesapiClientMetadata"] = {"source": "first" if page < 4 else "changed"}
                result = dict(data=[head], manualStart=False, nextCursor="second")
            else:
                assert params["cursor"] == "second"
                row = entry
                if phase == "transfer-changed" and page >= 2:
                    row = dict(entry, input=[dict(type="text", text="revised")])
                audit(phase, action="snapshot", page=page)
                result = dict(data=[row], manualStart=False, nextCursor=None)
        elif method in ("thread/queue/delete", "turn/steer"):
            assert phase in ("transfer-delete", "transfer-steer", "transfer-accepted", "transfer-ended") and page == 2
            record = recovery(PARENT)
            assert record["input"] == parts and record["clientUserMessageId"] == "original"
            assert record["queuedSubmissionId"] == "picked" and record["turnId"] == "guide"
            audit(phase, action=method, state=record["state"])
            if method == "thread/queue/delete":
                assert not deleted and params == dict(threadId=PARENT, queuedSubmissionId="picked")
                assert record["state"] == "unknown"
                if phase == "transfer-delete":
                    return
                deleted = True
                result = dict(deleted=True)
            else:
                assert deleted and record["state"] == "withdrawn"
                assert params == dict(threadId=PARENT, expectedTurnId="guide",
                                      clientUserMessageId="original", input=parts)
                if phase == "transfer-steer":
                    return
                assert not accepted
                accepted = True
                result = dict(turnId="guide")
        elif method == "turn/interrupt":
            assert phase == "transfer-ended" and accepted and params == dict(threadId=PARENT, turnId="guide")
            audit(phase, action=method)
            write(id=rpc, result={})
            notify("turn/completed", threadId=PARENT, turn=turn("guide", "interrupted"))
            continue
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)


def page_safety():
    """Replay the exact unconfirmed input left by transfer-submit."""
    original = recovery_path(PARENT).read_bytes()
    record = recovery(PARENT)
    roots = [PARENT, "secondary"]
    attempt = 0
    pending, tails, order = {}, {}, []
    late = None

    def reply(rpc, key, name, cursor=None, receipt=False):
        item = dict(id=name, type="agentMessage", text=name)
        if receipt:
            item = dict(id=name, type="userMessage", clientId=record["clientUserMessageId"], content=record["input"])
        write(id=rpc, result=dict(data=[dict(turnId=key, item=item, completedAtMs=1)], nextCursor=cursor))

    for raw in sys.stdin.buffer:
        req = json.loads(raw)
        if handle_project(ROOT, req, write) or req["method"] == "initialized":
            continue
        method, params, rpc = req["method"], req.get("params", {}), req["id"]
        owner = params.get("threadId")
        if method == "initialize":
            result = dict(userAgent="page-safety")
        elif method == "skills/list":
            result = dict(data=[dict(cwd=str(CWD), skills=[
                dict(name="fixture", path=str(SKILL), enabled=True, description="transfer")])])
        elif method == "thread/list":
            result = dict(data=[] if "ancestorThreadId" in params else [thread(k,False) for k in roots], nextCursor=None)
        elif method == "thread/read":
            assert owner in roots
            result = dict(thread=thread(owner,False))
        elif method == "thread/resume":
            assert owner in roots and params["initialTurnsPage"]["itemsView"] == "notLoaded"
            current = "recent" if owner == PARENT else owner
            result = dict(thread=thread(owner), model=params["model"], modelProvider=params["modelProvider"],
                          cwd=str(CWD), approvalsReviewer="user", sandbox=sandbox(params["sandbox"]),
                          approvalPolicy=params["approvalPolicy"],
                          initialTurnsPage=dict(data=[turn(current,"completed")],
                                                nextCursor="before" if owner == PARENT else None))
        elif method == "thread/turns/list":
            attempt += 1
            assert owner == PARENT and attempt <= 3 and not pending
            assert params["cursor"] == ("before" if attempt < 3 else "earlier")
            if attempt == 2:
                # The first failed page has an outstanding sibling. Its
                # response arrives during a retry of exactly the same cursor.
                assert recovery_path(PARENT).read_bytes() == original and late
                reply(late, "page1", "stale")
            if attempt == 3:
                assert not recovery_path(PARENT).exists()
            prefix = "page" if attempt < 3 else "late"
            order = [prefix+str(i) for i in (2,1,0)]
            result = dict(data=[turn(k,"completed") for k in order], nextCursor="earlier" if attempt<3 else None)
        elif method == "thread/items/list":
            key = params["turnId"]
            assert params["sortDirection"]=="asc" and params["limit"]==100
            if key == "recent":
                reply(rpc,key,key)
            elif key == "secondary":
                assert attempt==3 and set(pending)==set(order)
                for k in order:
                    reply(pending[k], k, "discard-"+k)
                (ROOT/"page-safe").touch()
                reply(rpc,key,key)
            elif params.get("cursor"):
                assert attempt==2 and key in order and key not in tails and params["cursor"]=="cursor-"+key
                tails[key]=rpc
                if len(tails)==3:
                    for k in order:
                        reply(tails[k], k, "row"+str(int(k[-1])*2+1))
                    pending.clear()
            else:
                assert key in order and key not in pending
                if not pending:
                    assert key==order[0]
                pending[key]=rpc
                if len(pending)==3:
                    if attempt==1:
                        reply(pending["page2"],"page2","too-early",receipt=True)
                        late=pending["page1"]
                        write(id=pending["page0"],error=dict(code=-32603,message="offline page unavailable"))
                        pending.clear()
                    elif attempt==2:
                        for k in order:
                            reply(pending[k],k,"row"+str(int(k[-1])*2),"cursor-"+k,receipt=k=="page2")
                    else:
                        notify("thread/name/updated", threadId=PARENT, threadName="switch-now")
            continue
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)


def lifecycle(change_model=False, restrict=False, busy=False):
    """Probe only previously visited idle roots. Delay unsubscribe until re-selection."""
    single_probe = change_model or restrict or busy
    label = "release-busy" if busy else "release-restrict" if restrict else "release-model" if change_model else "release"
    ended = False
    roots = [PARENT, "secondary"]
    resumed = set()
    probe = 0
    release_rpc = None
    detached = verified = False
    for raw in sys.stdin.buffer:
        request = json.loads(raw)
        method = request["method"]
        if method == "initialized":
            continue
        params, rpc = request.get("params", {}), request["id"]
        owner = params.get("threadId")
        if method == "thread/queue/list" and single_probe and detached and owner == PARENT:
            verified = True
        if method == "thread/queue/add" and busy:
            assert owner == PARENT and not ended and resumed == {PARENT}
            consume(rpc, params, "busy")
            continue
        if method == "thread/loaded/list":
            assert not busy or ended
            if probe >= (1 if single_probe else 3) and not params.get("cursor"):
                write(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            if not params.get("cursor"):
                probe += 1
                result = dict(data=["unrelated"], nextCursor="more")
            else:
                assert params["cursor"] == "more"
                result = dict(data=sorted(resumed), nextCursor=None)
        elif method == "thread/list" and params.get("limit") == 1:
            owner = params["ancestorThreadId"]
            assert owner in roots and set(params) == {"ancestorThreadId", "archived", "limit"}
            rows = []
            if not single_probe and probe == 1 and not params["archived"]:
                assert owner == PARENT
                rows = [dict(thread(CHILD), status=dict(type="active", activeFlags=["waitingOnApproval"]))]
                notify("thread/name/updated", threadId=PARENT, threadName="child-held")
                audit("release", action="child-held")
            result = dict(data=rows, nextCursor=None)
        elif method == "thread/backgroundTerminals/list":
            assert (single_probe or probe > 1) and owner in resumed
            rows = []
            if probe == 2:
                assert owner == "secondary"
                rows = [dict(itemId="term", processId="native", command="fixture", cwd=str(CWD))]
                notify("thread/name/updated", threadId=owner, threadName="terminal-held")
                audit("release", action="terminal-held")
            result = dict(data=rows, nextCursor=None)
        elif method == "thread/unsubscribe" and single_probe:
            assert owner == PARENT and probe == 1 and not detached
            detached = True
            if busy:
                assert ended
                audit(label,action="unsubscribed")
                write(id=rpc, result=dict(status="unsubscribed"))
                notify("thread/name/updated", threadId="secondary", threadName="released-idle")
                continue
            if restrict:
                # The thread stays loaded under its original permissions. The
                # same path now designates a different isolated test directory.
                CWD.rename(ROOT / "detached-project")
                CWD.mkdir()
            audit(label, action="unsubscribed")
            write(id=rpc, result=dict(status="unsubscribed"))
            notify("thread/name/updated", threadId="secondary", threadName="restrict" if restrict else "change-model")
            continue
        elif method == "thread/unsubscribe":
            assert probe == 3 and params == dict(threadId=PARENT) and release_rpc is None
            release_rpc = rpc
            audit("release", action="unsubscribing")
            notify("thread/name/updated", threadId=PARENT, threadName="unsubscribing")
            continue
        elif handle_project(ROOT, request, write):
            continue
        elif method == "initialize":
            result = dict(userAgent="lifecycle")
        elif method == "skills/list":
            result = dict(data=[])
        elif method == "thread/list":
            result = dict(data=[] if "ancestorThreadId" in params else [thread(key, False) for key in roots],
                          nextCursor=None)
        elif method == "thread/read":
            assert owner in roots
            result = dict(thread=thread(owner, owner in resumed))
            if release_rpc is not None and owner == PARENT:
                write(id=rpc, result=result)
                audit("release", action="unsubscribed")
                write(id=release_rpc, result=dict(status="unsubscribed"))
                release_rpc = None
                # No thread/closed: another subscriber still owns the loaded thread.
                continue
        elif method == "thread/resume" and single_probe and owner == PARENT and detached:
            assert verified and params == dict(threadId=PARENT, excludeTurns=True)
            audit(label, action="reattach")
            detached = False
            result = dict(thread=thread(owner), model="fixture-model", modelProvider=thread(owner)["modelProvider"],
                          cwd=str(CWD), approvalsReviewer="user",
                          sandbox=sandbox("danger-full-access" if restrict else "read-only"),
                          approvalPolicy="never" if restrict else "on-request", collaborationMode=dict(mode="default"))
        elif method == "thread/settings/update" and restrict:
            assert verified and not detached and params == dict(
                threadId=PARENT, approvalPolicy="on-request", sandboxPolicy=sandbox("read-only"))
            audit(label, action="read-only")
            write(id=rpc, result={})
            settings_updated(PARENT, "on-request", sandbox("read-only"), dict(mode="default"))
            continue
        elif method == "thread/settings/update" and change_model:
            assert owner in resumed and (owner != PARENT or not detached)
            assert set(params) == {"threadId", "model"} and params["model"] in ("replacement", "fixture-model")
            audit("release-model", action=owner + "-" + params["model"])
            write(id=rpc, result={})
            settings_updated(owner, "on-request", sandbox("read-only" if owner == PARENT else "workspace-write"),
                             dict(mode="default"), params["model"])
            continue
        elif method == "thread/resume":
            assert owner in roots and (owner != PARENT or release_rpc is None), (owner, probe, release_rpc)
            if restrict and owner == PARENT:
                assert params["sandbox"] == ("read-only" if owner in resumed else "danger-full-access")
            audit(label, action="resume-" + owner)
            resumed.add(owner)
            result = dict(thread=thread(owner), model=params["model"], modelProvider=params["modelProvider"],
                          cwd=str(CWD), approvalsReviewer="user", sandbox=sandbox(params["sandbox"]),
                          approvalPolicy=params["approvalPolicy"], initialTurnsPage=dict(data=[], nextCursor=None))
            if busy and owner == "secondary":
                assert not ended and probe==0
                write(id=rpc,result=result)
                audit(label,action="ended")
                ended = True
                notify("turn/completed", threadId=PARENT, turn=turn("busy","completed"))
                notify("thread/status/changed", threadId=PARENT, status=dict(type="idle"))
                continue
        elif method == "thread/turns/list":
            result = dict(data=[], nextCursor=None)
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)


def access_check(phase):
    """Independent launches over the same native project and thread."""
    stopped = phase in ("access-stop-resume", "access-stop-unverified")
    full = stopped or phase in ("access-cold", "access-downgrade", "access-stop", "access-damaged", "access-unreadable")
    saved = ROOT / "held-native.json"
    queue = [json.loads(saved.read_bytes())] if stopped else []
    resumed = False
    restricted = probing = delayed = False
    for raw in sys.stdin.buffer:
        request = json.loads(raw)
        method = request["method"]
        if method == "thread/queue/list" and phase.startswith("access-stop"):
            assert request["params"]["threadId"] == PARENT
            write(id=request["id"], result=dict(data=queue, manualStart=False, nextCursor=None))
            continue
        if method == "initialized" or handle_project(ROOT, request, write):
            if delayed and method == "thread/queue/list":
                delayed = False
                settings_updated(PARENT, "on-request", sandbox("read-only"), dict(mode="default"))
            continue
        params, rpc = request["params"], request["id"]
        owner = params.get("threadId")
        if method == "initialize":
            result = dict(userAgent="access-fixture")
        elif method == "skills/list":
            result = dict(data=[])
        elif method == "thread/list":
            if "ancestorThreadId" in params:
                assert params["ancestorThreadId"] in ([PARENT, "elsewhere"] if phase == "access-stop" else [PARENT])
                result = dict(data=[], nextCursor=None)
            else:
                assert params["projectId"] == project_id(ROOT, CWD)
                rows = [thread(PARENT, False)]
                if phase == "access-stop":
                    rows.append(thread("elsewhere", False))
                result = dict(data=rows, nextCursor=None)
        elif method == "thread/read":
            assert owner == PARENT and params["includeTurns"] is False
            result = dict(thread=thread(owner, probing))
        elif method == "thread/resume" and phase in ("access-custom-cold", "access-custom-changed"):
            assert owner == PARENT and not ({"permissions", "approvalPolicy", "sandbox"} & params.keys())
            result = dict(thread=thread(owner), model=params["model"], modelProvider=params["modelProvider"],
                          cwd=str(CWD), approvalsReviewer="user", activePermissionProfile=dict(id="sample"),
                          sandbox=dict(type="readOnly", networkAccess=phase == "access-custom-cold"),
                          approvalPolicy="on-request")
        elif method == "thread/resume" and probing:
            assert phase == "access-no-event" and params == dict(threadId=PARENT, excludeTurns=True)
            audit(phase, action="verify", permission="read-only")
            result = dict(thread=thread(owner), model="fixture-model", modelProvider=thread(owner)["modelProvider"],
                          cwd=str(CWD), approvalsReviewer="user", sandbox=sandbox("read-only"), approvalPolicy="on-request",
                          collaborationMode=dict(mode="default"))
        elif method == "thread/resume":
            assert phase != "access-stop-unverified" and "approvalsReviewer" not in params
            if stopped:
                assert not resumed and queue
            resumed = True
            assert owner == PARENT and Path(params["cwd"]) == CWD
            assert params["sandbox"] == ("danger-full-access" if full else "read-only"), (phase, params["sandbox"])
            assert params["approvalPolicy"] == ("never" if full else "on-request")
            audit(phase, action=method, permission=params["sandbox"])
            result = dict(thread=thread(owner), model=params["model"], modelProvider=params["modelProvider"],
                          approvalsReviewer="auto_review" if phase == "access-cold" else "user",
                          sandbox=sandbox(params["sandbox"]), approvalPolicy=params["approvalPolicy"])
        elif method == "thread/turns/list":
            assert owner == PARENT
            rows = []
            if stopped:
                assert params["sortDirection"] == "desc" and params["itemsView"] == "notLoaded"
                latest = dict(turn("halt", "interrupted"), completedAt=1714000000)
                if phase == "access-stop-unverified":
                    latest["completedAt"] = None  # Interrupted projection of an incomplete history.
                rows.append(latest)
            result = dict(data=rows, nextCursor=None)
        elif method == "thread/items/list":
            assert stopped and owner == PARENT and params["turnId"] == "halt"
            result = dict(data=[dict(turnId="halt", item=items("halt")[0])], nextCursor=None)
        elif method == "thread/queue/add" and phase == "access-stop":
            assert owner == PARENT and resumed and not queue
            if params["input"] == items("halt")[0]["content"]:
                consume(rpc, params, "halt")
                continue
            assert params["input"] == items("preserved")[0]["content"]
            queue.append(submission(params, "held-native"))
            saved.write_text(json.dumps(queue[0]), encoding="utf-8")
            notify("thread/queue/changed", threadId=PARENT)
            result = dict(queuedSubmission=queue[0])
        elif method == "turn/interrupt":
            assert phase == "access-stop" and queue and params == dict(threadId=PARENT, turnId="halt")
            write(id=rpc, result={})
            notify("turn/completed", threadId=PARENT, turn=dict(turn("halt", "interrupted"), completedAt=1714000000))
            continue
        elif method == "thread/queue/start":
            assert phase == "access-stop-resume" and resumed and len(queue) == 1
            assert params == dict(threadId=PARENT, queuedSubmissionId="held-native")
            audit(phase, action=method, permission="danger-full-access")
            entry = queue.pop()
            live = dict(turn("preserved", "inProgress"), clientTurnId=None)
            write(id=rpc, result=dict(turn=live))
            notify("thread/queue/changed", threadId=PARENT)
            notify("turn/started", threadId=PARENT, turn=live)
            notify("item/completed", threadId=PARENT, turnId="preserved",
                   item=dict(items("preserved")[0], clientId=entry["clientUserMessageId"]))
            notify("turn/completed", threadId=PARENT, turn=turn("preserved", "completed"))
            continue
        elif method == "thread/queue/add":
            assert full and owner == PARENT and params["input"] == items("cold")[0]["content"]
            audit(phase, action=method, permission="danger-full-access")
            consume(rpc, params, "cold")
            notify("turn/completed", threadId=owner, turn=turn("cold", "completed"))
            continue
        elif method == "permissionProfile/list" and phase.startswith("access-custom"):
            assert Path(params["cwd"]) == CWD
            if phase == "access-custom-disconnect":
                audit("catalog", state="disconnected")
                return
            if phase == "access-custom-error":
                audit("catalog", state="failed")
                write(id=rpc, error=dict(code=-32603, message="PRIVATE-FIXTURE-catalog"))
                continue
            if phase in ("access-custom-disabled", "access-custom-deleted"):
                if not params.get("cursor"):
                    result = dict(data=[dict(id="other", description="fixture", allowed=True)], nextCursor="final")
                else:
                    assert params["cursor"] == "final"
                    audit("catalog", state=phase)
                    rows = [] if phase == "access-custom-deleted" else [
                        dict(id="sample", description="fixture", allowed=False)]
                    result = dict(data=rows, nextCursor=None)
            else:
                result = dict(data=[dict(id="sample", description="fixture", allowed=True)], nextCursor=None)
        elif method == "thread/settings/update" and phase == "access-custom":
            assert params == dict(threadId=PARENT, permissions="sample", approvalPolicy="on-request")
            write(id=rpc, result={})
            settings_updated(owner, "on-request", dict(type="readOnly", networkAccess=True),
                             dict(mode="default"), profile=dict(id="sample"))
            continue
        elif method == "thread/settings/update" and phase == "access-reviewer":
            assert params == dict(threadId=PARENT, approvalPolicy="never", sandboxPolicy=sandbox("danger-full-access"))
            audit(phase, action=method, permission="danger-full-access")
            write(id=rpc, result={})
            settings_updated(owner, "never", params["sandboxPolicy"], dict(mode="default"), reviewer="unknown")
            continue
        elif method == "thread/settings/update" and phase == "access-plan":
            assert owner == PARENT and params["collaborationMode"]["mode"] == "plan"
            audit(phase, action=method, permission="read-only")
            write(id=rpc, result={})
            settings_updated(owner, "on-request", sandbox("read-only"),
                             dict(params["collaborationMode"], mode="default"))
            continue
        elif method == "thread/settings/update":
            assert owner == PARENT and phase in ("access-cold", "access-downgrade", "access-rejected", "access-dropped", "access-no-event")
            if "model" in params:
                assert restricted and full and params == dict(threadId=PARENT, model="replacement")
                audit(phase, action=method, permission="replacement")
                write(id=rpc, result={})
                settings_updated(owner, "on-request", sandbox("read-only"), dict(mode="default"), "replacement")
                continue
            assert set(params) == {"threadId", "approvalPolicy", "sandboxPolicy"}
            mode = "read-only" if full else "danger-full-access"
            assert params["sandboxPolicy"] == sandbox(mode)
            assert params["approvalPolicy"] == ("on-request" if full else "never")
            audit(phase, action=method, permission=mode)
            if phase == "access-downgrade":
                assert "fullAccess" not in json.loads((ROOT / "profile/thread-preferences.json").read_bytes())
                delayed = True
                write(id=rpc, result={})
                notify("thread/queue/changed", threadId=owner)
                continue
            if phase == "access-no-event":
                probing = True
                write(id=rpc, result={})
                continue
            if phase == "access-dropped":
                write(id=rpc, result={})
                return  # Accepted but no effective permission event.
            # A settings event alone must never authorize a failed request.
            settings_updated(owner, params["approvalPolicy"], params["sandboxPolicy"], dict(mode="default"))
            if not full:
                write(id=rpc, error=dict(code=-32602, message="fixture refusal"))
                continue
            restricted = True
            audit("policy", permission="readOnly")
            result = {}
        else:
            raise AssertionError(method)
        write(id=rpc, result=result)


def serve():
    count = int(SAVED.read_text()) if SAVED.exists() else 0
    approvals = set()
    other_skills = None
    queue = []
    submitted = set()
    stopped = False
    deleted = None
    plan = dict(mode="default", settings=dict(model="fixture-model", reasoning_effort=None, developer_instructions=None))
    policy = sandbox("read-only")
    approval = "on-request"
    hot = 0
    repairing = False
    recheck = None
    for raw in sys.stdin.buffer:
        request = json.loads(raw)
        method, rpc = request.get("method"), request.get("id")
        params = request.get("params", {})
        if method == "thread/list" and "projectId" in params and params["projectId"] is None:
            cwd = Path(params["cwd"])
            assert cwd in (CWD, OTHER) and project_id(ROOT, cwd) is None
            audit("import-search", directory=cwd.name, archived=params.get("archived", False))
        if method != "thread/queue/list" and handle_project(ROOT, request, write):
            continue
        if not method and rpc == "optional-answer":
            assert request["result"] == {"answers": {}}
            notify("serverRequest/resolved", threadId=PARENT, requestId=rpc)
            continue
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
            assert params["capabilities"]["optOutNotificationMethods"] == ["turn/diff/updated"]
            write(id=rpc, result={"userAgent": "session-fixture"})
        elif method == "initialized":
            continue
        elif method == "skills/list":
            cwd = Path(params["cwds"][0])
            assert cwd in (CWD, ROOT / "unrelated")
            skill = dict(name="fixture", description="inspect", path=str(cwd / "SKILL.md"), enabled=True)
            result = dict(data=[dict(cwd=str(cwd), skills=[skill, dict(skill, enabled=False)], errors=[])])
            if count == 1 and cwd == OTHER:
                # Release this project's marker only after returning the
                # foreign thread that the client must filter out.
                assert other_skills is None
                other_skills = dict(id=rpc, result=result)
                continue
            write(id=rpc, result=result)
        elif method == "thread/list" and "ancestorThreadId" in params:
            assert params == dict(ancestorThreadId=PARENT, limit=100, sortKey="updated_at")
            write(id=rpc, result=dict(data=[thread(CHILD, False)] if count and not awaiting else [], nextCursor=None))
        elif method == "thread/list" and params.get("projectId") is None:
            assert "projectId" in params and not params.get("archived")
            write(id=rpc, result=dict(data=[], nextCursor=None))
        elif method == "thread/list":
            assert params["modelProviders"] == []
            assert {"vscode", "subAgent", "subAgentThreadSpawn"} <= set(params["sourceKinds"])
            if params["projectId"] == project_id(ROOT, OTHER):
                assert count in (0, 1) and Path(params["cwd"]) == OTHER
                write(id=rpc, result=dict(data=[thread(PARENT, False)] if count else [], nextCursor=None))
                if count:
                    assert other_skills is not None
                    audit("other-project-list", awaiting=awaiting)
                    write(**other_skills)
                    other_skills = None
                continue
            assert params["projectId"] == project_id(ROOT, CWD) and Path(params["cwd"]) == CWD
            # Same directory, wrong native assignment. Never resume by path alone.
            foreign = dict(thread("unrelated"), projectId=project_id(ROOT, OTHER))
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
            assert Path(params["cwd"]) == CWD
            assert params["approvalPolicy"] == ("never" if params["sandbox"] == "danger-full-access" else "on-request")
            provider = params["modelProvider"]
            assert params["model"] == "fixture-model"
            assert params["config"]["model_providers"][provider]["base_url"] == "http://127.0.0.1:9/chosen"
            effective, approval = params["sandbox"], params["approvalPolicy"]
            if method == "thread/start":
                assert count == 0 and params["sandbox"] == "read-only" and params["historyMode"] == "paginated"
                assert params["projectId"] == project_id(ROOT, CWD) and not BINDING.exists()
                BINDING.write_text(json.dumps(dict(projectId=params["projectId"], modelProvider=provider)))
            else:
                assert owner == PARENT and params["excludeTurns"]
                assert "projectId" not in params and provider == thread(PARENT)["modelProvider"]
                stage = ROOT / "phase"
                phase = stage.read_text(encoding="ascii")
                assert phase in ("fresh", "sandbox-mismatch", "approval-mismatch", "restore")
                expected = "read-only" if count == 1 or phase != "fresh" else "danger-full-access"
                assert params["sandbox"] == expected, (count, expected, params["sandbox"])
                # An idle resume can be narrowed even on a new connection. Keep
                # each fault through the single recheck after settings/update.
                if phase in ("sandbox-mismatch", "approval-mismatch"):
                    assert count == 3 and not repairing
                    if phase == "sandbox-mismatch":
                        effective = "workspace-write"
                        requested, actual = params["sandbox"], effective
                    else:
                        approval = "never"
                        requested, actual = params["approvalPolicy"], approval
                    if recheck is None:
                        audit(phase, requested=requested, effective=actual)
                        recheck = phase
                        repairing = True
                    else:
                        assert recheck == phase
                        audit("recheck", phase=phase, requested=requested, effective=actual)
                        recheck = None
                        stage.write_text("approval-mismatch" if phase == "sandbox-mismatch" else "restore",
                                         encoding="ascii")
                elif count == 1 and not awaiting:
                    hot += 1
                    assert hot <= 5 and not repairing
                    if hot in (1, 3):
                        repairing = True
                        effective = "workspace-write"
                    elif hot == 4:
                        effective = "workspace-write"
                    audit("hot-resume", effective=effective)
            policy = sandbox(effective)
            native = thread(PARENT)
            if awaiting:
                native["status"] = active
            result = dict(thread=native, model=params["model"], modelProvider=provider,
                          approvalsReviewer="user", sandbox=sandbox(effective), approvalPolicy=approval)
            if method == "thread/resume":
                assert params["initialTurnsPage"] == dict(limit=12, sortDirection="desc", itemsView="notLoaded")
                result["initialTurnsPage"] = dict(data=[turn("t3", "failed") if count == 3 else
                    turn("t1", "inProgress" if awaiting else "completed")], nextCursor="older" if count == 3 else None)
            assert "approvalsReviewer" not in params
            write(id=rpc, result=result)
            if method == "thread/start":
                notify("thread/started", thread=thread(PARENT))
        elif method == "thread/settings/update":
            assert owner == PARENT
            previous = (plan, policy, approval)
            assert "approvalsReviewer" not in params
            if "collaborationMode" in params:
                assert set(params) == {"threadId", "collaborationMode"}
                plan = params["collaborationMode"]
                assert plan["mode"] == ("plan" if count == 1 else "default")
                settings = plan["settings"]
                assert settings["model"] == "fixture-model" and settings["developer_instructions"] is None
                assert "reasoning_effort" in settings
                audit("plan", mode=plan["mode"])
            else:
                assert set(params) == {"threadId", "sandboxPolicy", "approvalPolicy"}
                policy, approval = params["sandboxPolicy"], params["approvalPolicy"]
                required = "readOnly" if repairing else {1: "workspaceWrite", 2: "dangerFullAccess", 3: "readOnly"}[count]
                assert policy["type"] == required and approval == ("never" if count == 2 else "on-request")
                if count != 2:
                    assert not policy.get("networkAccess") and not policy.get("writableRoots")
                repairing = False
                audit("policy", permission=required)
            write(id=rpc, result={})
            if previous != (plan, policy, approval):
                settings_updated(owner, approval, policy, plan, reviewer="auto_review" if count == 2 else "user")
        elif method == "turn/steer":
            assert count == 2 and deleted and deleted["id"] in ("chosen", "reject", "uncertain")
            assert params == dict(threadId=PARENT, expectedTurnId="t2", input=deleted["input"],
                                  clientUserMessageId=deleted["clientUserMessageId"])
            audit("steer-attempt", selected=deleted["id"])
            if deleted["id"] == "reject":
                write(id=rpc, error=dict(code=-32602, message="PRIVATE-FIXTURE-rejection",
                                         data=provider_error({"activeTurnNotSteerable": {}})))
            elif deleted["id"] == "uncertain":
                write(id=rpc, result=dict(turnId="unexpected"))
            else:
                write(id=rpc, result=dict(turnId="t2"))
                notify("item/completed", threadId=PARENT, turnId="t2",
                       item=dict(items("t2")[1], clientId=deleted["clientUserMessageId"]))
            deleted = None
        elif method == "thread/queue/list":
            assert owner == PARENT and not params.get("cursor")
            audit("queue-snapshot", entries=[row["id"] for row in queue])
            write(id=rpc, result=dict(data=queue, manualStart=False, nextCursor=None))
        elif method == "thread/queue/update":
            assert set(params) == {"threadId", "queuedSubmissionId", "input"} and owner == PARENT
            assert params["queuedSubmissionId"] == "chosen"
            selected = next(row for row in queue if row["id"] == "chosen")
            updated = "  amended  " if selected["input"][0]["text"] == "adjust-t2" else "adjust-t2"
            assert params["input"] == [dict(selected["input"][0], text=updated), *selected["input"][1:]]
            assert selected["input"][1]["type"] == "skill"
            selected["input"] = params["input"]
            audit("queue-edit", text=updated, client=selected["clientUserMessageId"])
            notify("thread/queue/changed", threadId=owner)
            write(id=rpc, result=dict(queuedSubmission=selected))
        elif method == "thread/queue/reorder":
            assert params == dict(threadId=PARENT, queuedSubmissionIds=["chosen", "native-queued", "gone",
                                                                        "reject", "uncertain", "attachment"])
            queue[0], queue[1] = queue[1], queue[0]
            assert [item["id"] for item in queue] == params["queuedSubmissionIds"]
            write(id=rpc, result={})
            notify("thread/queue/changed", threadId=owner)
        elif method == "thread/queue/add" and stopped:
            assert not queue and count == 2 and owner == PARENT and plan["mode"] == "plan"
            assert params["input"] == items("continued")[0]["content"]
            queue.append(submission(params, "stopped-head"))
            write(id=rpc, result=dict(queuedSubmission=queue[0]))
            notify("thread/queue/changed", threadId=owner)
        elif method == "thread/queue/start":
            assert stopped and len(queue) == 1 and params == dict(threadId=PARENT, queuedSubmissionId="stopped-head")
            head = queue.pop(0)
            stopped = False
            live = dict(turn("continued", "inProgress"), clientTurnId=head["id"])
            notify("thread/queue/changed", threadId=owner)
            notify("turn/started", threadId=owner, turn=live)
            notify("item/completed", threadId=owner, turnId="continued",
                   item=dict(items("continued")[0], clientId=head["clientUserMessageId"]))
            notify("turn/completed", threadId=owner, turn=turn("continued", "completed"))
            write(id=rpc, result=dict(turn=live))
        elif method == "thread/queue/add" and params["input"][0]["text"] in ("later", "adjust-t2"):
            client = params["clientUserMessageId"]
            assert owner == PARENT and count == 2 and client.strip() and client not in submitted
            key, content = [("native-queued", [dict(type="text", text="later")]),
                            ("chosen", items("t2")[1]["content"])][len(submitted)]
            assert params["input"] == content
            submitted.add(client)
            native = [dict(content[0], text_elements=[]), *content[1:]]
            queued = dict(submission(params, key), input=native, responsesapiClientMetadata=None)
            queue.append(queued)
            if key == "native-queued":
                notify("thread/status/changed", threadId=owner,
                       status=dict(type="active", activeFlags=["waitingOnUserInput", "waitingOnApproval"]))
                for review in ("first", "second"):
                    notify("item/autoApprovalReview/started", threadId=owner, turnId="t2",
                           reviewId=review, startedAtMs=100, message="PRIVATE-FIXTURE-review")
                notify("item/autoApprovalReview/completed", threadId=owner, turnId="t2", reviewId="first")
                notify("autoApprovalReview/strictReviewRequired", threadId=owner, turnId="t2", startedAtMs=100)
                notify("modelProvider/authRecoveryStarted", threadId=owner, turnId="t2",
                       provider="fixture", message="PRIVATE-FIXTURE-credentials")
                notify("modelProvider/authRecoveryCompleted", threadId=owner, turnId="t1",
                       provider="fixture", message="stale")
                write(id="optional-answer", method="item/tool/requestUserInput",
                      params=dict(threadId=owner, turnId="t2", itemId="question", questions=[], isBlocking=False))
            if key == "chosen":
                notify("thread/status/changed", threadId=owner, status=dict(type="active", activeFlags=[]))
                notify("item/autoApprovalReview/completed", threadId=owner, turnId="t2", reviewId="second")
                notify("modelProvider/authRecoveryCompleted", threadId=owner, turnId="t2",
                       provider="fixture", message="PRIVATE-FIXTURE-finished")
                # Additional native entries have no local send receipt. Only
                # the original queue snapshot can supply these inputs.
                for entry, parts in (
                    ("gone", [dict(type="text", text="consumed elsewhere")]),
                    ("reject", [dict(type="text", text="recover me"), content[1]]),
                    ("uncertain", [dict(type="text", text="check before sending")]),
                    ("attachment", [dict(type="text", text="keep attachment"),
                                    dict(type="localImage", path=str(CWD / "example.png"))]),
                ):
                    queue.append(dict(id=entry, input=parts, clientUserMessageId="remote-" + entry,
                                      responsesapiClientMetadata=None))
            notify("thread/queue/changed", threadId=owner)
            write(id=rpc, result=dict(queuedSubmission=queued))
        elif method == "thread/queue/delete":
            key = params["queuedSubmissionId"]
            assert params == dict(threadId=PARENT, queuedSubmissionId=key) and deleted is None
            selected = next(row for row in queue if row["id"] == key)
            queue.remove(selected)
            if key in ("chosen", "reject", "uncertain"):
                deleted = selected
            audit("queue-removal", selected=key, deleted=key != "gone")
            write(id=rpc, result=dict(deleted=key != "gone"))
            notify("thread/queue/changed", threadId=owner)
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
                rows.insert(1, turn("continued", "completed"))
                write(id=rpc, result=dict(data=rows[1:], nextCursor=None))
            else:
                write(id=rpc, result=dict(data=rows[:1], nextCursor="older" if len(rows) > 1 else None))
        elif method == "thread/items/read":
            assert count == 3 and params == dict(threadId=PARENT, turnId="t1", itemIds=["tool"])
            write(id=rpc, result=dict(data=[dict(turnId="t1", item=items("t1")[2], startedAtMs=100,
                                                  completedAtMs=110, outputDeferred=False)]))
        elif method == "thread/items/list":
            key = params["turnId"]
            assert params["deferOutput"] == dict(commandExecution=True, mcpToolCall=True)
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
            if count == 3 and key == "t1":
                rows[2]["outputDeferred"] = True
                rows[2]["item"].pop("aggregatedOutput")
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
        elif method == "thread/queue/add":
            count += 1
            assert owner == PARENT and count <= 3 and not queue
            assert plan["mode"] == ("plan" if count == 2 else "default")
            key = f"t{count}"
            expected = [dict(type="text", text="input-" + key)]
            if count == 1:
                expected.append(dict(type="skill", name="fixture", path=str(SKILL)))
            assert params["input"] == expected
            assert policy["type"] == ["readOnly", "workspaceWrite", "dangerFullAccess"][count-1]
            assert approval == ("never" if count == 3 else "on-request")
            SAVED.write_text(str(count))
            consume(rpc, params, key)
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
            elif count == 2:
                for status in ("inProgress", "completed", "inProgress"):
                    notify("turn/plan/updated", threadId=owner, turnId=key,
                           plan=[dict(step="repeatable step", status=status)])
                for turn_id in (key, "t1"):
                    notify("model/rerouted", threadId=owner, turnId=turn_id, fromModel="fixture-model",
                           toModel="alternate" if turn_id == key else "stale", reason="highRiskCyberActivity")
            elif count == 3:
                write(id="abandoned", method="item/fileChange/requestApproval",
                      params=dict(threadId=owner, turnId=key, itemId="stale"))
                return  # Disconnect before any terminal notification.
        elif method == "turn/interrupt":
            assert count == 2 and not stopped and params == dict(threadId=PARENT, turnId="t2") and not queue
            stopped = True
            write(id=rpc, result={})
            notify("turn/completed", threadId=PARENT, turn=turn("t2", "interrupted"))
        else:
            raise AssertionError(method)


if __name__ == "__main__":
    try:
        phase = (ROOT / "phase").read_text(encoding="ascii")
        if phase in ("goals", "goal-reconnect"):
            collaboration(phase == "goal-reconnect")
        elif phase == "page-safety":
            page_safety()
        elif phase.startswith("transfer-"):
            transfer_check(phase)
        elif phase in ("access-release", "access-release-model", "access-release-restrict","access-release-busy"):
            lifecycle(phase == "access-release-model", phase == "access-release-restrict", phase == "access-release-busy")
        elif phase.startswith("access-"):
            access_check(phase)
        elif phase == "navigation":
            navigation()
        elif phase == "history":
            history()
        elif phase == "switching":
            switching()
        else:
            serve()
    except Exception:
        (ROOT / "server-failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        raise
