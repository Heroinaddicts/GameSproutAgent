"""Exercise the native project RPCs without changing any project files."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile

from DesktopFixture import arguments, handle_project, project_id, run
from MappedProjectFixture import checked_path


@contextmanager
def project_parent(root, mapped):
    if mapped is None:
        base = root / "projects"
        base.mkdir()
        yield base
        return
    parent = checked_path(mapped, 4)
    checked_path(root, 3)
    base = Path(tempfile.mkdtemp(prefix="AgentApp 项目 & ", dir=parent))
    original = base.resolve(strict=True)
    info = base.stat()
    try:
        yield base
    finally:
        checked_path(base, 4)
        if base.resolve(strict=True) != original or not os.path.samestat(info, base.stat()):
            raise RuntimeError("Mapped directory changed during the test. Cleanup refused.")
        shutil.rmtree(base)


MODEL = dict(id="local", name="Local", model="fixture-model", baseUrl="http://127.0.0.1:9/v1", contextWindow=0)
PROVIDER = "agentapp_" + hashlib.sha256(json.dumps([MODEL["id"], MODEL["baseUrl"]],
                                                  separators=(",", ":")).encode()).hexdigest()


def serve():
    root = Path(os.environ["AGENT_FIXTURE_ROOT"])
    config = json.loads((root / "project-stage.json").read_bytes())
    base, stage = Path(config["base"]), config["stage"]
    mapped = config["mapped"]
    first, second = base / "工程 A & B", base / "second"
    reject_rename = True
    archive_owner = None
    removal_checks = 0
    goal_reads = set()
    removing = False
    reads = 0
    search_roots = ["returning"] + [f"root-{i}" for i in range(1, 65)] if stage == "search-batches" else []
    checking = stage in ("receipts", "receipts-cold")
    read_file = root / "peer-receipt.json"
    receipt = json.loads(read_file.read_bytes()) if stage == "receipts-cold" else None
    checked_conflict = False

    def save_receipt(revision, position=None):
        nonlocal receipt
        receipt = dict(revision=revision, firstUnread=position)
        read_file.write_text(json.dumps(receipt), encoding="utf-8")
        return receipt

    def send(**fields):
        print(json.dumps(fields), flush=True)

    def thread(key, cwd):
        return dict(id=key, cwd=str(cwd), source="vscode", parentThreadId=None, attachedToThreadId=None,
                    projectId=project_id(root, cwd), status=dict(type="idle"), ephemeral=False,
                    canAcceptDirectInput=True, modelProvider=PROVIDER, model=MODEL["model"], turns=[],
                    preview="Returning session", path=str(root / f"{key}.jsonl"))

    def goal(key, status):
        return dict(threadId=key, objective="Offline check", status=status, tokenBudget=None,
                    tokensUsed=10, timeUsedSeconds=1, createdAt=100, updatedAt=101)

    def empty(key):
        row = dict(thread(key, second), preview="", name="Named without a turn")
        if key == "foreign":
            row["projectId"] = project_id(root, first) or "elsewhere"
        if key == "other":
            row["cwd"] = str(base)
        if key == "child":
            row["parentThreadId"] = "parent"
        if key == "temporary":
            row["ephemeral"] = True
        return row

    for line in sys.stdin.buffer:
        req = json.loads(line)
        method, params = req["method"], req.get("params") or {}
        if method == "initialized":
            continue
        if mapped:
            assert method != "project/import", "Reassigned an unverified mapped-drive thread"
            assert not (method == "thread/list" and "projectId" in params and params["projectId"] is None)
            if method == "thread/read":
                assert removing and params["includeTurns"] is False, "Read mapped history outside removal preflight"
        if method == "project/delete":
            removing = False
        if method.startswith("project/") or method in ("thread/read", "thread/readState/update", "thread/turns/list",
                                                        "thread/items/read",
                                                        "thread/searchOccurrences", "thread/resume", "thread/delete",
                                                        "thread/archive", "thread/unarchive", "thread/start", "turn/start",
                                                        "thread/queue/add"):
            with (root / "project-rpcs").open("a", encoding="ascii") as log:
                print(json.dumps([stage, method, params.get("threadId"), params.get("idempotencyKey"),
                                  params.get("threads")]), file=log)
        if method == "project/list":
            if stage == "bad-list":
                send(id=req["id"], result=dict(data=[], nextCursor="repeated"))
                continue
            params["limit"] = 1  # Exercise publication of a complete multipage snapshot.
        if stage == "fresh" and method == "project/update" and reject_rename:
            reject_rename = False
            send(id=req["id"], error=dict(code=-32602, message="Synthetic rejection"))
            continue
        if stage == "unavailable":
            assert method not in {"thread/start", "thread/resume", "skills/list", "thread/queue/add",
                                  "thread/delete", "thread/archive", "turn/start",
                                  "thread/goal/set", "thread/goal/clear"}, method
            if method == "project/delete":
                assert removal_checks == 13 and params["projectId"] == config["owner"]
                assert {(7, "offline"), (8, "blind"), (9, "offline"), (10, "blind"),
                        (11, "offline"), (12, "offline"), (13, "offline"), (13, "blind")} <= goal_reads
            if method == "thread/goal/get":
                key = params["threadId"]
                assert removing and key in ("offline", "blind") and params == dict(threadId=key)
                assert (removal_checks, key) not in goal_reads
                goal_reads.add((removal_checks, key))
                if (removal_checks, key) in ((7, "offline"), (8, "blind")):
                    send(id=req["id"], result=dict(goal=goal(key, "active")))
                elif removal_checks == 9 and key == "offline":
                    send(id=req["id"], error=dict(code=-32603, message="Synthetic unavailable goal"))
                elif removal_checks == 10 and key == "blind":
                    send(id=req["id"], result=dict(goal=goal("different-thread", "paused")))
                elif removal_checks == 11 and key == "offline":
                    send(id=req["id"], result={})
                else:
                    send(id=req["id"], result=dict(goal=goal(key, "paused") if key == "blind" else None))
                continue
            if method == "thread/read":
                key = params["threadId"]
                assert removing and key in ("blind", "away") and params == dict(threadId=key, includeTurns=False)
                if key == "blind" and removal_checks == 6:
                    send(id=req["id"], error=dict(code=-32600, message="Synthetic unavailable metadata"))
                    continue
                row = dict(thread(key, base / "missing-project"), name="Empty", preview="",
                           projectId=config["owner"] if key == "blind" else "different-project",
                           status=dict(type="notLoaded" if key == "blind" else "active"))
                send(id=req["id"], result=dict(thread=row))
                continue
            if method == "thread/queue/list":
                assert params["limit"] == 1 and params["threadId"] in ("offline", "worker", "blind")
                if removal_checks == 12 and params["threadId"] == "offline":
                    assert (12, "offline") in goal_reads
                    send(method="thread/goal/updated", params=dict(threadId="offline", goal=goal("offline", "active")))
                if (params["threadId"], removal_checks) in (("worker", 1), ("blind", 5)):
                    send(id=req["id"], result=dict(data=[dict(id="pending")], manualStart=False, nextCursor=None))
                    continue
                if params["threadId"] == "worker" and removal_checks == 2:
                    send(id=req["id"], error=dict(code=-32603, message="Synthetic queue read failure"))
                    continue
                if params["threadId"] == "offline" and removal_checks == 4:
                    send(id=req["id"], result=dict(data=[], manualStart=False, nextCursor="another"))
                    continue
        if method == "thread/list" and params.get("useStateDbOnly"):
            removing = True
            assert "cwd" not in params
            rows = []
            if "ancestorThreadId" in params:
                assert "projectId" not in params
                if stage == "unavailable" and not params.get("archived"):
                    assert params["ancestorThreadId"] in ("offline", "blind")
                    if params["ancestorThreadId"] == "offline":
                        rows = [dict(thread("worker", second), projectId=None, parentThreadId="offline")]
            elif stage == "unavailable":
                assert params["projectId"] == config["owner"]
                if not params.get("archived"):
                    removal_checks += 1
                    rows = [dict(thread("offline", first), projectId=config["owner"],
                                 status=dict(type="active" if removal_checks == 3 else "notLoaded"))]
            elif stage == "reopen" and params["projectId"] == project_id(root, first):
                rows = [thread("past" if params.get("archived") else "returning", first)]
            send(id=req["id"], result=dict(data=rows, nextCursor=None))
            continue
        if method == "thread/list" and params.get("archived") and params["projectId"] is None:
            cwd = Path(params["cwd"])
            assert params["modelProviders"] == [] and cwd in (first, second)
            assert sorted(params["sourceKinds"]) == ["appServer", "vscode"]
            assert "includedThreadIds" not in params
            if not params.get("cursor"):
                # Bad archived rows must pass the same ownership checks as active ones.
                rows = [dict(thread("past-assigned", cwd), projectId="unrelated"),
                        dict(thread("past-child", cwd), parentThreadId="parent"),
                        thread("past-outside", base), dict(thread("past-ephemeral", cwd), ephemeral=True),
                        dict(thread("past-cli", cwd), source="cli")]
                send(id=req["id"], result=dict(data=rows, nextCursor="next"))
            else:
                assert params["cursor"] == "next"
                rows = []
                if cwd == second:
                    rows = [empty("archived")]  # Also in the named-empty hints.
                elif stage == "reopen":
                    assert archive_owner is None
                    rows = [thread("past", first), thread("past-changed", first)]
                send(id=req["id"], result=dict(data=rows, nextCursor=None))
            continue
        if method in ("project/create", "project/import"):
            target = Path(params["roots"][0]["path"])
            assert target in (first, second) and project_id(root, target) is None
            if stage == "reconnect":
                # Persist the native side, then disconnect before the notification or reply.
                assert method == "project/create"
                assert handle_project(root, req, lambda **kw: None)
                return
            if mapped:
                assert method == "project/create" and params["metadata"]["agentapp.rootDriveIdentity"]
            elif stage == "reopen":
                assert method == "project/import" and sorted(params["threads"]) == ["past", "returning"]
            elif target == second:
                assert method == "project/import" and sorted(params["threads"]) == ["archived", "empty"]
            else:
                assert method == "project/create"
        if handle_project(root, req, send):
            if method == "project/import" and "past" in params["threads"]:
                archive_owner = project_id(root, first)
            if method == "project/delete" and params["projectId"] == archive_owner:
                archive_owner = None
            continue
        if method == "initialize":
            assert "turn/diff/updated" in params["capabilities"]["optOutNotificationMethods"]
            result = {"userAgent": "project-fixture"}
        elif method == "skills/list":
            result = {"data": []}
            if stage == "history":
                assert not params.get("forceReload")
                result = dict(data=[dict(cwd=str(first), skills=[], errors=[dict(
                    path=str(first / "not-displayed"), message="private fixture detail")])])
        elif method == "thread/list":
            if "ancestorThreadId" in params:
                assert params["ancestorThreadId"] in (search_roots or (
                    ("returning", "unavailable", "moving") if checking else ("returning", "empty")))
                result = dict(data=[], nextCursor=None)
            elif params.get("archived") and "includedThreadIds" in params:
                batch = params["includedThreadIds"]
                assert 0 < len(batch) <= 100
                result = dict(data=[empty("archived")] if "archived" in batch else [], nextCursor=None)
            elif params.get("archived"):
                assert archive_owner and params["projectId"] == archive_owner and Path(params["cwd"]) == first
                result = dict(data=[thread("past", first)], nextCursor=None)
            elif params["projectId"] is None:
                cwd = Path(params["cwd"])
                assert cwd in (first, second) and params["modelProviders"] == []
                assert sorted(params["sourceKinds"]) == ["appServer", "vscode"]
                row = thread("returning", cwd)
                # Deliberately return out-of-scope results despite the filter.
                if not params.get("cursor"):
                    invalid = [dict(row, id="assigned", projectId="other-project"),
                               dict(row, id="nested", parentThreadId="other-thread"),
                               dict(row, id="outside", cwd=str(base)),
                               dict(row, id="attached", attachedToThreadId="parent"),
                               dict(row, id="transient", ephemeral=True),
                               dict(row, id="cli", source="cli"),
                               dict(row, id="agent", source={"subAgent": "review"})]
                    result = dict(data=invalid, nextCursor="next")
                else:
                    assert params["cursor"] == "next"
                    result = dict(data=[row, dict(row, id="changed")] if stage == "reopen" else [], nextCursor=None)
            else:
                pid = params["projectId"]
                returning = stage in ("reopen", "history") and pid == project_id(root, first)
                result = dict(data=[thread("returning", first)] if returning else [], nextCursor=None)
                if search_roots:
                    assert pid == project_id(root, first) and Path(params["cwd"]) == first
                    result["data"] = [thread(key, first) for key in search_roots]
                if checking:
                    assert pid == project_id(root, first) and Path(params["cwd"]) == first
                    result["data"] = [thread(key, first) for key in ("returning", "unavailable", "moving")]
                    result["data"].append(dict(thread("outsider", first), projectId="other"))
                    result["readStates"] = None if stage == "receipts-cold" else {
                        "returning": dict(revision="index", firstUnread=None),
                        "moving": dict(revision="list-only", firstUnread=dict(type="threadStart")),
                        "outsider": dict(revision="outside", firstUnread=None)}
        elif method == "thread/readState/update":
            assert stage == "receipts" and receipt
            previous = receipt["revision"]
            assert params == dict(threadId="returning", expectedRevision=previous,
                                  operation=dict(type="unread" if previous == "e" else "read"))
            if previous == "a":
                result = dict(readState=save_receipt("b"))
                send(method="thread/readState/changed", params=dict(threadId="returning",
                     readState=save_receipt("c", dict(type="turn", turnId="newer"))))
            elif previous == "c":
                save_receipt("d", dict(type="threadStart"))
                send(id=req["id"], error=dict(code=-32600, message="Synthetic conflict",
                     data=dict(reason="readStateConflict", readState=receipt)))
                continue
            elif previous == "d":
                save_receipt("d2", dict(type="threadStart"))
                send(id=req["id"], error=dict(code=-32600, message="Synthetic incomplete conflict",
                     data=dict(reason="readStateConflict", readState=dict(revision="d2", firstUnread={}))))
                continue
            elif previous == "d2":
                assert checked_conflict
                result = dict(readState=save_receipt("e"))
            else:
                assert previous == "e"
                result = dict(readState=save_receipt("f", dict(type="threadStart")))
        elif method == "thread/searchOccurrences" and search_roots:
            key = params["threadId"]
            assert key in search_roots and params["searchTerm"] == "Batch" and params["limit"] == 20
            cursor = params.get("cursor")
            assert not cursor or (key == "returning" and cursor in ("20", "40", "60", "80", "100"))
            start = int(cursor or 0)
            total = 101 if key == "returning" else int(key == search_roots[-1])
            end = min(start + 20, total)
            result = dict(data=[dict(turnId=key, itemId=str(i), snippet=f"Batch {i}",
                                     snippetMatchRange=dict(start=0, end=5), turnCursor=key)
                                for i in range(start, end)], nextCursor=str(end) if end < total else None)
        elif method == "thread/searchOccurrences":
            assert stage == "receipts" and params["threadId"] in ("returning", "unavailable")
            assert params["searchTerm"] == "Needle term" and params["limit"] == 20
            result = dict(data=[], nextCursor=None)
            if params["threadId"] == "returning":
                cursor = params.get("cursor")
                assert cursor in (None, "second")
                number = "2" if cursor else "1"
                prefix = "🧭 " if cursor else ""
                start = len(prefix.encode("utf-16-le")) // 2
                result = dict(data=[dict(turnId="turn-" + number, itemId="item-" + number,
                                         snippet=prefix + "Needle term " + number, snippetMatchRange=dict(start=start, end=start+11),
                                         turnCursor="turn-cursor-" + number)], nextCursor=None if cursor else "second")
                if cursor:
                    result["data"].append(dict(result["data"][0], snippetMatchRange=dict(start=1, end=2)))
        elif method == "thread/turns/list" and checking:
            number = params["cursor"][-1]
            assert number in ("1", "2")
            assert params == dict(threadId="returning", cursor="turn-cursor-" + number, limit=1,
                                  sortDirection="desc", itemsView="notLoaded")
            result = dict(data=[dict(id="turn-" + number, status="completed", items=[])], nextCursor="not-the-live-page")
        elif method == "thread/items/read" and checking:
            number = params["turnId"][-1]
            assert number in ("1", "2")
            assert params == dict(threadId="returning", turnId="turn-" + number, itemIds=["item-" + number])
            message = (dict(type="agentMessage", id="item-2", text="🧭 **Needle** term 2") if number == "2"
                       else dict(type="userMessage", id="item-1", content=[
                           dict(type="text", text="Needle"), dict(type="text", text="term 1")]))
            result = dict(data=[dict(turnId="turn-" + number, item=message, outputDeferred=False, completedAtMs=12)])
        elif method == "thread/read":
            key = params["threadId"]
            assert params.get("includeTurns") is False
            if key == "stale":
                send(id=req["id"], error=dict(code=-32602, message="Unknown ID"))
                continue
            if key in search_roots:
                row = thread(key, first)
            elif checking and key in ("moving", "unavailable"):
                row = thread(key, first)
                if key == "moving":
                    row["projectId"] = "other"
            elif key in ("changed", "past-changed"):
                # Assignment was changed after the initial unassigned listing.
                row = dict(thread(key, first), projectId="new-owner")
            elif key in ("returning", "past"):
                row = thread(key, first)
            else:
                assert key in ("empty", "archived", "foreign", "other", "child", "temporary"), key
                row = empty(key)
            result = dict(thread=row)
            if checking and key == "returning":
                assert not receipt or receipt["revision"] != "d", "Redundant metadata read after typed conflict"
                if receipt and receipt["revision"] == "d2":
                    assert not checked_conflict
                    checked_conflict = True
                if not receipt:
                    send(method="thread/readState/changed", params=dict(threadId=key,
                         readState=save_receipt("a", dict(type="turn", turnId="seen"))))
                    result["readState"] = dict(revision="late", firstUnread=None)
                else:
                    result["readState"] = receipt
        elif method == "thread/resume":
            assert params["threadId"] == "returning" and project_id(root, first)
            assert params["sandbox"] == "read-only" and params["approvalPolicy"] == "on-request"
            assert Path(params["cwd"]) == first and params["model"] == MODEL["model"]
            assert params["modelProvider"] == PROVIDER
            assert params["excludeTurns"] and params["initialTurnsPage"] == dict(
                limit=12, sortDirection="desc", itemsView="notLoaded")
            result = dict(thread=thread("returning", first), model=params["model"], modelProvider=PROVIDER,
                          initialTurnsPage=dict(data=[], nextCursor=None, backwardsCursor=None),
                          sandbox=dict(type="readOnly", networkAccess=False), approvalPolicy=params["approvalPolicy"],
                          approvalsReviewer="user")
            if stage == "history":
                result["initialTurnsPage"]["data"] = [dict(id="turn", status="inProgress", items=[]),
                                                       dict(id="past", status="completed", items=[])]
        elif stage == "history" and method == "thread/items/list" and params["turnId"] == "past":
            assert params["threadId"] == "returning"
            result = dict(data=[dict(turnId="past", completedAtMs=None, outputDeferred=False,
                                    item=dict(type="commandExecution", id="log", command="background",
                                              aggregatedOutput="early\n", status="inProgress"))], nextCursor=None)
        elif stage == "history" and method == "thread/items/list":
            assert params["threadId"] == "returning" and params["turnId"] == "turn"
            assert params["deferOutput"] == dict(commandExecution=True, mcpToolCall=True)
            for key, delta in (("answer", "middle-end"), ("repeat", "哈"), ("won", "stream")):
                send(method="item/agentMessage/delta", params=dict(threadId="returning", turnId="turn",
                                                                itemId=key, delta=delta))
            send(method="item/commandExecution/outputDelta", params=dict(
                threadId="returning", turnId="turn", itemId="log", delta="tick\n"))
            result = dict(data=[
                dict(turnId="turn", completedAtMs=1, outputDeferred=True,
                     item=dict(type="commandExecution", id="cmd", command="fixture", status="completed", exitCode=0)),
                dict(turnId="turn", completedAtMs=2, outputDeferred=False,
                     item=dict(type="fileChange", id="patch", changes=[dict(path="a.txt", diff="visible diff")])),
                dict(turnId="turn", completedAtMs=None, outputDeferred=False,
                     item=dict(type="agentMessage", id="answer", text="start-middle")),
                dict(turnId="turn", completedAtMs=None, outputDeferred=False,
                     item=dict(type="agentMessage", id="repeat", text="哈")),
                dict(turnId="turn", completedAtMs=None, outputDeferred=False,
                     item=dict(type="agentMessage", id="won", text="earlier")),
                dict(turnId="turn", completedAtMs=None, outputDeferred=False,
                     item=dict(type="commandExecution", id="log", command="foreground",
                               aggregatedOutput="tick\n", status="inProgress"))], nextCursor=None)
        elif stage == "history" and method == "thread/items/read" and reads == 0:
            reads += 1
            assert params["threadId"] == "returning" and params["turnId"] == "turn"
            assert sorted(params["itemIds"]) == ["answer", "log", "repeat", "won"]
            send(method="item/completed", params=dict(threadId="returning", turnId="turn",
                 item=dict(id="won", type="agentMessage", text="final wins")))
            send(method="item/commandExecution/outputDelta", params=dict(
                threadId="returning", turnId="past", itemId="log", delta="after turn"))
            # Exact reads can be reordered and can trail item/completed.
            result = dict(data=[dict(turnId="turn", completedAtMs=None, outputDeferred=False, item=item)
                for item in [dict(id="log", type="commandExecution", command="foreground",
                                  aggregatedOutput="tick\ntick\n", status="inProgress"),
                             dict(id="won", type="agentMessage", text="stale"),
                             dict(id="repeat", type="agentMessage", text="哈哈"),
                             dict(id="answer", type="agentMessage", text="start-middle-end")]])
        elif stage == "history" and method == "thread/items/read":
            reads += 1
            assert reads == 2 and params == dict(threadId="returning", turnId="turn", itemIds=["cmd"])
            send(method="item/completed", params=dict(threadId="returning", turnId="past",
                 item=dict(id="log", type="commandExecution", command="background", status="completed",
                           aggregatedOutput="background finished", exitCode=0)))
            send(method="item/agentMessage/delta", params=dict(threadId="returning", turnId="turn",
                                                               itemId="repeat", delta="哈"))
            send(method="item/completed", params=dict(threadId="returning", turnId="turn",
                 item=dict(id="answer", type="agentMessage", text="native complete")))
            send(method="item/agentMessage/delta", params=dict(threadId="returning", turnId="turn",
                                                            itemId="answer", delta="late"))
            result = dict(data=[dict(turnId="turn", completedAtMs=1, outputDeferred=False,
                                    item=dict(type="commandExecution", id="cmd", command="fixture", exitCode=0,
                                              status="completed", aggregatedOutput="full saved output"))])
        else:
            raise AssertionError(method)
        send(id=req["id"], result=result)


def check(args, root, base):
    for directory in ("工程 A & B", "second"):
        (base / directory).mkdir()
        (base / directory / "keep.txt").write_bytes(directory.encode())
    (base / "plain.txt").write_bytes(b"not a directory")

    def inventory():
        return {p.relative_to(base): None if p.is_dir() else p.read_bytes() for p in base.rglob("*")}

    before = inventory()
    profile = root / "profile"
    selection = profile / "project-selection.json"
    records = root / "peer-projects.json"

    def launch(stage, old_id=""):
        config = dict(stage=stage, base=str(base), mapped=bool(args.mapped_root), owner=old_id)
        (root / "project-stage.json").write_text(json.dumps(config), encoding="utf-8")
        env = dict(AGENT_PROJECT_STAGE=stage, AGENT_PROJECT_ROOT=base, AGENT_PROJECT_ID=old_id)
        if args.mapped_root:
            env["AGENT_PROJECT_MAPPED"] = "1"
        result = run(args, root, Path(__file__), env=env)
        assert ("PROJECT_OK " + stage).encode() in result.stdout, stage
        assert inventory() == before, "A project operation changed files in the selected directory"
        assert not (profile / "desktop-projects.json").exists()

    launch("fresh")
    original = records.read_bytes()
    projects = json.loads(original)
    cache = selection.read_bytes()
    assert set(json.loads(cache)) == {"version", "activeProject"}
    active = json.loads(cache)["activeProject"]
    assert len(projects) == 2 and projects[active]["name"] == "保留在列表中的工程"
    assert project_id(root, base / "工程 A & B") == active
    for project in projects.values():
        assert bool(project["metadata"]["agentapp.rootDriveIdentity"]) == bool(args.mapped_root)

    changed = json.loads(original)
    changed[active]["metadata"]["agentapp.rootDriveIdentity"] = "//fixture.invalid/unrelated"
    records.write_text(json.dumps(changed), encoding="utf-8")
    launch("identity")
    assert json.loads(records.read_bytes()) == changed

    offline = json.loads(original)[active]
    offline["roots"][0]["path"] = str(base / "missing-project")
    records.write_text(json.dumps({active: offline}), encoding="utf-8")
    launch("unavailable", active)
    assert not json.loads(records.read_bytes())
    selection.write_bytes(cache)

    duplicate = dict(projects, duplicate=projects[active])
    records.write_text(json.dumps(duplicate), encoding="utf-8")
    launch("duplicate-id")
    launch("bad-list")
    extra = dict(projects, zero=dict(id="zero", name="Zero", roots=[], metadata={}),
                 multi=dict(id="multi", name="Many", roots=[p["roots"][0] for p in projects.values()], metadata={}))
    records.write_text(json.dumps(extra), encoding="utf-8")
    launch("unsupported")
    records.write_bytes(original)
    selection.write_bytes(b"{")
    launch("selection")
    selection.write_bytes(cache)
    launch("restore")
    launch("removed")
    assert not json.loads(records.read_bytes())
    launch("reconnect")
    assert not json.loads(records.read_bytes())

    prefs = profile / "thread-preferences.json"
    prefs.write_text(json.dumps(dict(version=1, selected={active: "returning"}, readOnly=["returning"],
                                     namedEmpty=[])), encoding="utf-8")
    (profile / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=MODEL["id"], profiles=[MODEL])), encoding="utf-8")
    launch("mapped-reopen" if args.mapped_root else "reopen", active)
    calls = [json.loads(line) for line in (root / "project-rpcs").read_text(encoding="ascii").splitlines()]
    assert not any(method in ("thread/delete", "thread/archive", "thread/unarchive", "thread/start", "turn/start",
                              "thread/queue/add")
                   for _, method, *_ in calls)
    assert sum(stage == "unavailable" and method == "project/delete" for stage, method, *_ in calls) == 1
    keys = [key for _, _, _, key, _ in calls if key]
    assert len(set(keys)) == len(keys) == 5, "Duplicated project creation or replayed idempotency key"
    new_id = project_id(root, base / "工程 A & B")
    assert new_id and new_id != active
    saved = json.loads(prefs.read_bytes())
    if args.mapped_root:
        assert not any(method in ("project/import", "thread/resume") for _, method, *_ in calls)
        assert all(stage in ("unavailable", "mapped-reopen") for stage, method, *_ in calls if method == "thread/read")
        assert "returning" in saved["readOnly"] and new_id not in saved["selected"]
        return
    assert [tid for _, method, tid, *_ in calls if method == "thread/resume"] == ["returning"] * 2
    assert [sorted(ids) for _, method, _, _, ids in calls if method == "project/import"] == [
        ["archived", "empty"], ["past", "returning"], ["past", "returning"]]
    reads = [tid for _, method, tid, *_ in calls if method == "thread/read"]
    assert reads.count("archived") == 1 and reads.count("past") == reads.count("past-changed") == 2
    assert saved["selected"][new_id] == "returning" and "returning" in saved["readOnly"]
    launch("history")
    launch("search-batches")
    launch("receipts")

    def recovery_file(key):
        return profile / ("input-recovery-" + hashlib.sha256(key.encode()).hexdigest() + ".json")

    # One structurally valid receipt belongs to a different project scope.
    # An unrelated damaged file must not affect the selected root.
    mismatched = dict(version=1, threadId="moving", record=dict(
        id="9fdb04bf-98ba-45ac-806b-5cc4351fda3b", clientUserMessageId="pending", scope="0" * 64,
        state="submission", input=[dict(type="text", text="not for this project")]))
    originals = {"moving": json.dumps(mismatched).encode(), "unavailable": b"{"}
    for key, original in originals.items():
        recovery_file(key).write_bytes(original)
    launch("receipts-cold")
    assert all(recovery_file(key).read_bytes() == original for key, original in originals.items())
    audit = [json.loads(line) for line in (root / "project-rpcs").read_text(encoding="ascii").splitlines()]
    searched = [tid for stage, method, tid, *_ in audit
                if stage == "search-batches" and method == "thread/searchOccurrences"]
    assert searched == ["returning"] * 6 + [f"root-{i}" for i in range(1, 65)]
    actions = [(method, tid) for stage, method, tid, *_ in audit if stage.startswith("receipts")]
    assert actions.count(("thread/readState/update", "returning")) == 5
    assert actions.count(("thread/turns/list", "returning")) == actions.count(("thread/items/read", "returning")) == 2
    assert actions.count(("thread/resume", "returning")) == 2
    assert sorted(tid for method, tid in actions if method == "thread/searchOccurrences") == [
        "returning", "returning", "unavailable"]
    assert not any(method in ("thread/start", "turn/start", "thread/queue/add", "thread/archive", "thread/delete")
                   for method, _ in actions)


if __name__ == "__main__" and len(sys.argv) == 1:
    serve()
elif __name__ == "__main__":
    args = arguments()
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as folder:
        root = Path(folder)
        with project_parent(root, args.mapped_root) as base:
            check(args, root, base)
