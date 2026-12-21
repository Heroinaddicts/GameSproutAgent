"""Offline App Server conversation for the Qt workbench. No command is executed."""
import json
import os
from pathlib import Path
import sys
import time
import traceback

from DesktopFixture import handle_project, project_id

ROOT = Path(os.environ["AGENT_FIXTURE_ROOT"])
PROJECT = ROOT / "project"
MAIN, CHILD, NESTED, OTHER = "primary", "worker", "inspector", "other"
FORK = "planning-fork"
SKILL = PROJECT / "SKILL.md"
FIRST = "请帮我整理本周的更新，写一份简短的发布说明。"
SECOND = "再整理一份面向开发者的变更清单。"
COMMAND = "git log -3 --oneline"
STEER = "请保留原有顺序。"
LATER = "下一轮请生成简短摘要。"
RECOVER = "请检查文档格式。"
PLAN = "先梳理接口与行为变化，再按影响范围分组。"
BINDINGS = ROOT / "ui-bindings.json"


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
    names = {MAIN: "本周发布说明", CHILD: "核对更新记录", NESTED: "检查编辑器改动", OTHER: "备注整理", FORK: "发布说明分支"}
    binding = json.loads(BINDINGS.read_bytes())[MAIN if child else key]
    return dict(id=key, cwd=str(PROJECT), name=names.get(key), **binding,
                source=source, parentThreadId=parent, forkedFromId=MAIN if key == FORK else None,
                canAcceptDirectInput=not child if loaded else None,
                status={"type": "idle" if loaded else "notLoaded"}, turns=[])


def thread_result(key, params):
    if "threadId" not in params:
        assert params["projectId"] == project_id(ROOT, PROJECT)
        bindings = json.loads(BINDINGS.read_bytes()) if BINDINGS.exists() else {}
        assert key not in bindings
        bindings[key] = dict(projectId=params["projectId"], modelProvider=params["modelProvider"])
        BINDINGS.write_text(json.dumps(bindings), encoding="utf-8")
    else:
        assert "projectId" not in params and thread(key)["modelProvider"] == params["modelProvider"]
    sandbox = {
        "read-only": dict(type="readOnly", networkAccess=False),
        "workspace-write": dict(type="workspaceWrite", networkAccess=False),
        "danger-full-access": dict(type="dangerFullAccess"),
    }[params["sandbox"]]
    return dict(thread=thread(key), model=params["model"], modelProvider=params["modelProvider"], cwd=str(PROJECT),
                sandbox=sandbox, approvalPolicy=params["approvalPolicy"])


def turn(key, status):
    return dict(id=key, status=status, items=[], itemsView="notLoaded", error=None)


def items(key):
    if key == "inspect":
        return [dict(id="inspection",type="reasoning",summary=["正在对比编辑器改动，核实光标定位与选区恢复的影响。"]),
                dict(id="compare", type="fileChange", status="inProgress",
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
        return [user, dict(id="steered", type="userMessage", content=[dict(type="text", text=STEER),
                      dict(type="skill",name="summary",path=str(SKILL))]),
                dict(id="proposal",type="plan",text=PLAN),
                dict(id="impact",type="reasoning",summary=["已区分接口与行为变化，接下来核对各个模块的依赖关系。"])]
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
    allowed = denied = stopped = renamed = deleted = False
    checked = set()
    plan = steered = removed = rejected = False
    transfer = None
    submitted = set()
    queue = []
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
                emit(id="session-choice", method="item/commandExecution/requestApproval",
                     params=dict(threadId=MAIN, turnId="t1", itemId="permission", command=COMMAND,
                                 cwd=str(PROJECT), availableDecisions=["decline", "acceptForSession"]))
            elif rpc == "session-choice":
                assert req["result"] == {"decision": "acceptForSession"}
                notify("thread/status/changed", threadId=MAIN, status=dict(type="active",activeFlags=["waitingOnUserInput"]))
                emit(id="question", method="item/tool/requestUserInput",
                     params=dict(threadId=MAIN, turnId="t1", itemId="question-choice", questions=[
                         dict(id="style",header="写作风格",question="请选择发布说明的风格。",
                              options=[dict(label="简洁", description="每项一句话")],isOther=False,isSecret=False)]))
            elif rpc == "question":
                assert req["result"] == {"answers": {"style": {"answers": ["简洁"]}}}
                emit(id="form",method="mcpServer/elicitation/request",
                     params=dict(threadId=MAIN,turnId="t1",serverName="示例服务",mode="form",message="请确认份数。",
                                 requestedSchema=dict(type="object",properties={"copies":dict(
                                     type="integer",title="份数",minimum=1,maximum=3)},required=["copies"])))
            elif rpc == "form":
                assert req["result"] == {"action":"accept","content":{"copies":2},"_meta":None}
                notify("thread/status/changed", threadId=MAIN, status=dict(type="active",activeFlags=["waitingOnApproval"]))
                unrelated = dict(id="other-file",type="fileChange",status="inProgress",changes=[
                    dict(path="docs/unrelated.md",kind=dict(type="add"),diff="+unrelated")])
                notify("item/started",threadId=MAIN,turnId="t1",item=unrelated)
                emit(id="file-review",method="item/fileChange/requestApproval",
                     params=dict(threadId=MAIN,turnId="t1",itemId="notes",reason="核对发布说明"))
                hold_reply("diff")
                notify("item/started",threadId=MAIN,turnId="t1",
                       item=dict(id="notes",type="fileChange",status="inProgress",changes=[]))
                changes = [dict(path="docs/发布说明.md",kind=dict(type="update",move_path=None),
                                diff="@@ -1 +1 @@\n-草稿\n+发布说明 <b>初稿</b>")]
                notify("item/fileChange/patchUpdated",threadId=MAIN,turnId="t1",itemId="notes",changes=changes)
                notify("item/fileChange/patchUpdated",threadId=MAIN,turnId="t1",itemId="other-file",
                       changes=unrelated["changes"])
            elif rpc == "file-review":
                assert req["result"] == {"decision":"accept"}
                notify("item/completed",threadId=MAIN,turnId="t1",item=dict(unrelated,status="declined"))
                notify("item/completed",threadId=MAIN,turnId="t1",
                       item=dict(id="notes",type="fileChange",status="completed",changes=changes))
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
        if method == "thread/queue/list":
            assert owner and not params.get("cursor")
            if queue and not (ROOT / "queue-released").exists():
                hold_reply("queue")
            emit(id=rpc,result=dict(data=queue if owner == MAIN else [],manualStart=False,nextCursor=None))
            continue
        if handle_project(ROOT,req,emit):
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
                assert ancestor in (MAIN, OTHER, FORK, "replacement")
                if "sortKey" not in params:
                    archived = params.get("archived", False)
                    assert set(params) <= {"ancestorThreadId", "limit", "archived"}
                    assert ancestor == "replacement" and restored and renamed and archived not in checked
                    checked.add(archived)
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
            if params.get("projectId") is None:
                assert "projectId" in params
                emit(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            if params.get("searchTerm"):
                assert stopped and params["projectId"] == project_id(ROOT, PROJECT)
                assert params["searchTerm"] == "发布说明" and not params.get("archived")
                (ROOT / "searched").touch()
                emit(id=rpc, result=dict(data=[thread(MAIN, False)], nextCursor=None))
                continue
            if params.get("archived"):
                assert stopped and params["projectId"] == project_id(ROOT, PROJECT)
                (ROOT / "archives-read").touch()
                emit(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            if params["projectId"] == project_id(ROOT, ROOT / "spare"):
                assert not started or deleted, "project switched before thread/start finished"
                if not restored:
                    hold_reply("list")
                emit(id=rpc, result=dict(data=[], nextCursor=None))
                continue
            assert params["projectId"] == project_id(ROOT,PROJECT) and Path(params["cwd"]) == PROJECT
            rows = [thread(MAIN)] if started else []
            if restored:
                rows = [thread(OTHER, False), thread(MAIN, False)]
            if (ROOT / "forked").is_file():
                rows.append(thread(FORK, False))
            emit(id=rpc, result=dict(data=rows, nextCursor=None))
        elif method == "thread/fork":
            assert owner == MAIN and not restored and stopped and not (ROOT / "forked").exists()
            assert params["excludeTurns"] and not params.get("attachToSource") and not params.get("ephemeral")
            assert not {"projectId","dynamicTools","_projectId","_profileId"} & params.keys()
            assert Path(params["cwd"]) == PROJECT and params["model"] == "fixture-model"
            assert params["approvalPolicy"] == "on-request" and params["sandbox"] == "read-only"
            bindings = json.loads(BINDINGS.read_bytes())
            assert params["modelProvider"] == bindings[MAIN]["modelProvider"]
            bindings[FORK] = bindings[MAIN]
            BINDINGS.write_text(json.dumps(bindings), encoding="utf-8")
            (ROOT / "forked").touch()
            emit(id=rpc,result=thread_result(FORK,params))
            notify("thread/started",thread=thread(FORK))
        elif method == "thread/name/set":
            assert restored and owner == "replacement" and not renamed and params["name"] == "版本复核"
            renamed = True
            emit(id=rpc, result={})
        elif method == "thread/delete":
            assert restored and owner == "replacement" and checked == {False, True} and not deleted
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
        elif method == "thread/settings/update":
            assert owner == MAIN and count == 1 and denied and not plan
            mode = params["collaborationMode"]
            assert mode["mode"] == "plan" and mode["settings"]["model"] == "fixture-model"
            assert mode["settings"]["developer_instructions"] is None and "reasoning_effort" in mode["settings"]
            plan = True
            emit(id=rpc,result={})
            notify("thread/settings/updated",threadId=MAIN,threadSettings=dict(
                cwd=str(PROJECT),approvalPolicy="on-request",sandboxPolicy=dict(type="workspaceWrite",networkAccess=False),
                model="fixture-model",modelProvider=thread(MAIN)["modelProvider"],collaborationMode=mode))
        elif method == "turn/start":
            assert plan == (count == 1)
            assert owner == MAIN and started and count < 2 and (count == 0 or denied)
            assert params["sandboxPolicy"]["type"] == "workspaceWrite" and params["approvalPolicy"] == "on-request"
            count += 1
            key = f"t{count}"
            user = items(key)[0]
            assert params["input"] == user["content"]
            live = turn(key, "inProgress")
            emit(id=rpc, result=dict(turn=live))
            notify("turn/started", threadId=MAIN, turn=live)
            if count == 1:
                hold_reply("receipt")
            notify("item/completed", threadId=MAIN, turnId=key, item=user)
            if count == 1:
                notify("item/reasoning/summaryTextDelta", threadId=MAIN, turnId=key, itemId="reason", delta="正在核对")
                notify("item/reasoning/textDelta", threadId=MAIN, turnId=key, itemId="reason", delta="not-public-fixture")
                hold_reply("thinking")
                notify("item/completed", threadId=MAIN, turnId=key, item=items(key)[1])
                notify("turn/plan/updated", threadId=MAIN, turnId=key, explanation="已整理最近三次提交。",
                       plan=[dict(step="检查工作区变化", status="inProgress")])
                notify("item/started", threadId=MAIN, turnId=key,
                       item=dict(id="status", type="commandExecution", command="git status --short", status="inProgress"))
                emit(id=7, method="item/commandExecution/requestApproval",
                     params=dict(threadId=MAIN, turnId=key, itemId="log", command=COMMAND, cwd=str(PROJECT),
                                 availableDecisions=["accept","decline","cancel"]))
            else:
                notify("item/completed",threadId=MAIN,turnId=key,item=items("t2")[3])
                notify("item/started",threadId=MAIN,turnId=key,item=dict(id="proposal",type="plan",text=""))
                notify("item/plan/delta",threadId=MAIN,turnId=key,itemId="proposal",delta="先梳理接口与行为变化")
        elif method == "turn/steer":
            assert count == 2 and transfer and len(queue) == 1 and queue[0]["id"] == "queued-native"
            assert params == dict(threadId=MAIN,expectedTurnId="t2",input=transfer["input"],
                                  clientUserMessageId=transfer["clientUserMessageId"])
            pending, transfer = transfer, None
            if pending["id"] == "to-recover":
                assert steered and not rejected
                rejected = True
                emit(id=rpc,error=dict(code=-32602,message="offline fixture refusal"))
                continue
            assert not steered and pending["id"] == "to-steer"
            steered = True
            emit(id=rpc,result=dict(turnId="t2"))
            notify("item/completed",threadId=MAIN,turnId="t2",item=items("t2")[1])
            notify("item/completed",threadId=MAIN,turnId="t2",item=items("t2")[2])
        elif method == "thread/queue/add":
            assert count == 2 and not removed and owner == MAIN
            message = params["clientUserMessageId"]
            assert message.strip() and message not in submitted
            submitted.add(message)
            if not queue:
                assert len(submitted) == 1 and params["input"] == [dict(type="text",text=LATER)]
                key = "queued-native"
            elif not steered:
                assert len(submitted) == 2 and params["input"] == items("t2")[1]["content"]
                key = "to-steer"
                hold_reply("edit")
            else:
                assert not rejected and len(submitted) == 3 and params["input"] == [dict(type="text",text=RECOVER)]
                key = "to-recover"
            queue.append(dict(id=key,input=params["input"],clientUserMessageId=message,responsesapiClientMetadata=None))
            notify("thread/queue/changed",threadId=MAIN)
            emit(id=rpc,result=dict(queuedSubmission=queue[-1]))
        elif method == "thread/queue/delete":
            assert transfer is None and params == dict(threadId=MAIN,queuedSubmissionId=queue[-1]["id"])
            if len(queue) == 2:
                (ROOT / "transfer-started").touch()
                transfer = queue.pop()
            else:
                assert rejected and queue.pop()["id"] == "queued-native"
                removed = True
            emit(id=rpc,result=dict(deleted=True))
            notify("thread/queue/changed",threadId=MAIN)
        elif method == "turn/interrupt":
            assert count == 2 and not stopped and owner == MAIN and params["turnId"] == "t2"
            assert steered and rejected and removed and not queue and len(submitted) == 3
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
