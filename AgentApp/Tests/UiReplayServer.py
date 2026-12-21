"""Offline App Server conversation for the Qt workbench. No command is executed."""
import json
import os
from pathlib import Path
import sys
import time
import traceback

ROOT = Path(os.environ["AGENT_FIXTURE_ROOT"])
PROJECT = ROOT / "project"
MAIN, CHILD, NESTED, OTHER = "primary", "worker", "inspector", "other"
SKILL = PROJECT / "SKILL.md"
FIRST = "请帮我整理本周的更新，写一份简短的发布说明。"
SECOND = "再整理一份面向开发者的变更清单。"
COMMAND = "git log -3 --oneline"


def emit(**fields):
    print(json.dumps(fields), flush=True)


def notify(method, **params):
    emit(method=method, params=params)


def hold_reply(stage):
    """Do not resolve the RPC until the UI has checked the pending state."""
    (ROOT / (stage + "-pending")).touch()
    deadline = time.monotonic() + 10
    while not (ROOT / (stage + "-released")).exists():
        if time.monotonic() > deadline:
            raise AssertionError("No UI acknowledgement for " + stage)
        time.sleep(0.01)


def thread(key, loaded=True):
    parent = {CHILD: MAIN, NESTED: CHILD}.get(key)
    child = bool(parent)
    source = {"subAgent": {"thread_spawn": {"parent_thread_id": parent, "depth": 2 if key == NESTED else 1}}} if child else "vscode"
    names = {MAIN: "本周发布说明", CHILD: "核对更新记录", NESTED: "检查编辑器改动", OTHER: "备注整理"}
    return dict(id=key, cwd=str(PROJECT), name=names.get(key),
                source=source, parentThreadId=parent,
                canAcceptDirectInput=not child if loaded else None,
                status={"type": "idle" if loaded else "notLoaded"}, turns=[])


def thread_result(key, params):
    sandbox = {
        "read-only": dict(type="readOnly", networkAccess=False),
        "workspace-write": dict(type="workspaceWrite", networkAccess=False),
        "danger-full-access": dict(type="dangerFullAccess"),
    }[params["sandbox"]]
    return dict(thread=thread(key), model=params["model"], modelProvider=params["modelProvider"],
                sandbox=sandbox, approvalPolicy=params["approvalPolicy"])


def turn(key, status):
    return dict(id=key, status=status, items=[], itemsView="notLoaded", error=None)


def items(key):
    if key == "inspect":
        return [dict(id="compare", type="fileChange", status="inProgress",
                     changes=[dict(path="docs/editor/更新说明.md", kind={"type": "update"}, diff="")]),
                dict(id="summary", type="commandExecution", status="inProgress",
                     command="git log --oneline -- src/components/editor/workspace/commands/selection/"
                             "history/restore/selection_history_controller.cpp")]
    if key == "old-service":
        return [dict(id="old", type="agentMessage", text="第二会话的历史记录。")]
    if key == "review":
        return [dict(id="answer", type="agentMessage", text="子线程已核对三项更新。")]
    content = [dict(type="text", text=FIRST if key == "t1" else SECOND)]
    user = dict(id="question", type="userMessage", content=content)
    if key == "t2":
        return [user]
    content.append(dict(type="skill", name="summary", path=str(SKILL)))
    return [user, dict(id="reason", type="reasoning", summary=["正在核对最近三次提交，按用户可见变化整理。"]),
            dict(id="log", type="commandExecution", command=COMMAND, status="completed", exitCode=0,
                 aggregatedOutput="c318be1 优化搜索结果排序\n1d78ab2 新增标签筛选\n97bac24 修复编辑器光标跳动"),
            dict(id="answer", type="agentMessage",
                 text="**本周更新**\n\n- 搜索结果会优先展示更相关的记录。\n- 新增标签筛选，查找常用笔记更方便。\n- 修复了编辑长文时光标偶尔跳动的问题。")]


def serve():
    restored = (ROOT / "other-created").exists()
    count = 0
    started = False
    allowed = denied = stopped = checked = renamed = deleted = False
    for line in sys.stdin.buffer:
        req = json.loads(line)
        method, rpc = req.get("method"), req.get("id")
        params = req.get("params", {})
        owner = params.get("threadId")
        if not method:
            if rpc == "child-permission":
                assert stopped and req["result"] == {"decision": "decline"}
                (ROOT / "child-declined").touch()
            elif rpc == 7:
                assert count == 1 and not allowed and req["result"] == {"decision": "accept"}
                allowed = True
                emit(id="7", method="item/permissions/requestApproval",
                     params=dict(threadId=MAIN, turnId="t1", itemId="network", reason="是否允许本轮访问网络？",
                                 permissions={"network": {"enabled": True}}))
            else:
                assert rpc == "7" and allowed and not denied
                assert req["result"] == {"permissions": {}, "scope": "turn"}
                denied = True
                notify("item/completed", threadId=MAIN, turnId="t1", item=dict(
                    id="status", type="commandExecution", command="git status --short",
                    status="completed", exitCode=0, aggregatedOutput=""))
                for item in items("t1")[2:]:
                    notify("item/completed", threadId=MAIN, turnId="t1", item=item)
                notify("thread/tokenUsage/updated", threadId=MAIN, turnId="t1",
                       tokenUsage=dict(total=dict(totalTokens=912, inputTokens=684, outputTokens=228),
                                       last=dict(totalTokens=912), modelContextWindow=128000))
                notify("thread/started", thread=dict(thread(CHILD), status=dict(type="active")))
                notify("thread/started", thread=thread(NESTED))
                notify("turn/completed", threadId=MAIN, turn=turn("t1", "completed"))
            continue
        if method == "initialize":
            emit(id=rpc, result=dict(userAgent="ui-workbench"))
        elif method == "initialized":
            continue
        elif method == "skills/list":
            if Path(params["cwds"][0]) == ROOT / "spare":
                emit(id=rpc, result=dict(data=[]))
                continue
            assert Path(params["cwds"][0]) == PROJECT
            skill = dict(name="summary", enabled=True, path=str(SKILL), description="整理发布说明")
            emit(id=rpc, result=dict(data=[dict(cwd=str(PROJECT), skills=[skill], errors=[])]))
        elif method == "thread/list":
            if "ancestorThreadId" in params:
                ancestor = params["ancestorThreadId"]
                assert params["limit"] == 100
                assert ancestor in (MAIN, OTHER, "replacement")
                if "sortKey" not in params:
                    assert set(params) == {"ancestorThreadId", "limit"}
                    assert ancestor == "replacement" and restored and renamed and not checked
                    checked = True
                    emit(id=rpc, result=dict(data=[], nextCursor=None))
                    continue
                assert params["sortKey"] == "updated_at"
                assert set(params) <= {"ancestorThreadId", "limit", "cursor", "sortKey"}
                if ancestor == MAIN and (restored or denied):
                    # Newest descendant precedes its parent, across native pages.
                    if not params.get("cursor"):
                        emit(id=rpc, result=dict(data=[thread(NESTED, False)], nextCursor="older-agents"))
                    else:
                        assert params["cursor"] == "older-agents"
                        child = thread(CHILD, False)
                        if restored:
                            hold_reply("branch")
                            child["name"] = "复核发布说明"
                            (ROOT / "descendants-loaded").touch()
                        emit(id=rpc, result=dict(data=[child], nextCursor=None))
                else:
                    emit(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            if Path(params["cwd"]) == ROOT / "spare":
                assert not started or deleted, "project switched before thread/start finished"
                if not restored:
                    hold_reply("list")
                emit(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            assert Path(params["cwd"]) == PROJECT
            rows = [thread(MAIN)] if started else []
            if restored:
                rows = [thread(OTHER, False), thread(MAIN, False)]
            emit(id=rpc, result=dict(data=rows, nextCursor=None))
        elif method == "thread/name/set":
            assert restored and owner == "replacement" and not renamed and params["name"] == "版本复核"
            renamed = True
            emit(id=rpc, result={})
        elif method == "thread/delete":
            assert restored and owner == "replacement" and checked and not deleted
            deleted = True
            (ROOT / "deleted").touch()
            emit(id=rpc, result={})
        elif method in ("thread/start", "thread/resume"):
            assert Path(params["cwd"]) == PROJECT and params["approvalPolicy"] == "on-request"
            assert params["sandbox"] == "workspace-write"
            provider = params["modelProvider"]
            base = params["config"]["model_providers"][provider]["base_url"]
            if params["model"] == "fixture-other":
                assert method == "thread/start" and not restored and stopped and (ROOT / "verified").is_file()
                assert base == "http://127.0.0.1:9/other" and not (ROOT / "other-created").exists()
                (ROOT / "other-created").touch()
                emit(id=rpc, result=thread_result(OTHER, params))
                continue
            assert params["model"] == "fixture-model" and base == "http://127.0.0.1:9/chosen"
            if restored:
                assert method == "thread/start" and not started
                started = True
                (ROOT / "replacement-created").touch()
                emit(id=rpc, result=thread_result("replacement", params))
                continue
            if method == "thread/start":
                assert not started
                started = True
                hold_reply("create")
            else:
                assert started and owner == MAIN
            emit(id=rpc, result=thread_result(MAIN, params))
        elif method == "turn/start":
            assert owner == MAIN and started and count < 2 and (count == 0 or denied)
            assert params["sandboxPolicy"]["type"] == "workspaceWrite" and params["approvalPolicy"] == "on-request"
            count += 1
            key = f"t{count}"
            user = items(key)[0]
            assert params["input"] == user["content"]
            live = turn(key, "inProgress")
            emit(id=rpc, result=dict(turn=live))
            notify("turn/started", threadId=MAIN, turn=live)
            notify("item/completed", threadId=MAIN, turnId=key, item=user)
            if count == 1:
                notify("item/reasoning/summaryTextDelta", threadId=MAIN, turnId=key, itemId="reason", delta="正在核对")
                notify("item/completed", threadId=MAIN, turnId=key, item=items(key)[1])
                notify("turn/plan/updated", threadId=MAIN, turnId=key, explanation="已整理最近三次提交。",
                       plan=[dict(step="检查工作区变化", status="inProgress")])
                notify("item/started", threadId=MAIN, turnId=key,
                       item=dict(id="status", type="commandExecution", command="git status --short", status="inProgress"))
                emit(id=7, method="item/commandExecution/requestApproval",
                     params=dict(threadId=MAIN, turnId=key, itemId="log", command=COMMAND, cwd=str(PROJECT)))
        elif method == "turn/interrupt":
            assert count == 2 and not stopped and owner == MAIN and params["turnId"] == "t2"
            stopped = True
            emit(id=rpc, result={})
            notify("thread/status/changed", threadId=CHILD, status=dict(type="idle"))
            emit(id="child-permission", method="item/fileChange/requestApproval",
                 params=dict(threadId=CHILD, turnId="review", itemId="edit", reason="子线程申请修改文件"))
            notify("turn/completed", threadId=MAIN, turn=turn("t2", "interrupted"))
        elif method == "thread/read":
            assert params["includeTurns"] is False
            assert (restored and owner == OTHER) or (stopped and owner in (MAIN, CHILD, NESTED))
            if owner == MAIN:
                notify("turn/completed", threadId=NESTED, turn=turn("inspect", "completed"))
            emit(id=rpc, result=dict(thread=thread(owner, False)))
        elif method == "thread/turns/list":
            if owner == NESTED:
                emit(id=rpc, result=dict(data=[turn("inspect", "inProgress")], nextCursor=None))
                continue
            if owner == OTHER:
                assert restored
                emit(id=rpc, result=dict(data=[turn("old-service", "completed")], nextCursor=None))
                continue
            assert owner in (MAIN, CHILD)
            if owner == CHILD:
                emit(id=rpc, result=dict(data=[turn("review", "completed")], nextCursor=None))
            elif params.get("cursor"):
                assert params["cursor"] == "older" and stopped and denied
                (ROOT / "verified").write_text("approved declined interrupted paginated", encoding="ascii")
                emit(id=rpc, result=dict(data=[turn("t1", "completed")], nextCursor=None))
            else:
                emit(id=rpc, result=dict(data=[turn("t2", "interrupted")] if stopped else [],
                                        nextCursor="older" if stopped else None))
        elif method == "thread/items/list":
            key = params["turnId"]
            assert owner == {"review": CHILD, "old-service": OTHER, "inspect": NESTED}.get(key, MAIN)
            if key == "inspect":
                notify("turn/plan/updated", threadId=owner, turnId=key,
                       explanation="已定位到光标跳动的修复记录，正在核对涉及的文件和版本。",
                       plan=[dict(step="核对编辑器改动并整理发布说明", status="inProgress")])
            rows = [dict(turnId=key, item=entry, startedAtMs=100, completedAtMs=None if key=="inspect" else 110)
                    for entry in items(key)]
            emit(id=rpc, result=dict(data=rows, nextCursor=None))
        else:
            raise AssertionError(method)


if __name__ == "__main__":
    try:
        serve()
    except Exception:
        (ROOT / "server-failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        raise
