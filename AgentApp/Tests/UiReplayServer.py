"""Offline App Server conversation for the Qt workbench. No command is executed."""
import json
import os
from pathlib import Path
import sys
import time
import traceback

from DesktopFixture import REA_TOOLS, handle_project, project_id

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
DIRECT = ("当前回合请列出验证范围。", "请标记待核对项。", "只列出工作概要。")
AFTER_STOP = "从待发队首开始。"
AFTER_ADVANCE = "请整理第三轮。"
PROBE = "请保留到下一轮。"
PLAN = "先梳理接口与行为变化，再按影响范围分组。"
EDITED = "请保留原有顺序。\n补一份变更记录。"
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
    return dict(id=key, cwd=str(PROJECT), name=names.get(key), ephemeral=False, **binding,
                source=source, parentThreadId=parent, forkedFromId=MAIN if key == FORK else None,
                canAcceptDirectInput=not child if loaded else None,
                status={"type": "idle" if loaded else "notLoaded"}, turns=[])


def collaboration(model):
    mode = "plan" if (ROOT / "mode-plan").exists() else "default"
    return dict(mode=mode, settings=dict(model=model, reasoning_effort=None, developer_instructions=None))


def read_state(owner, marks):
    if owner in (CHILD, NESTED):
        return None
    revision = marks if owner == MAIN else 0
    return dict(revision=f"seen-{revision}", firstUnread=dict(type="threadStart") if revision % 2 else None)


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
        "workspace-write": workspace_policy(working_scope()),
        "danger-full-access": dict(type="dangerFullAccess"),
    }[params["sandbox"]]
    result = dict(thread=thread(key), model=params["model"], modelProvider=params["modelProvider"], cwd=str(PROJECT),
                  sandbox=sandbox, approvalPolicy=params["approvalPolicy"], approvalsReviewer="user")
    if key == MAIN and params.get("threadId") == MAIN:
        result["collaborationMode"] = collaboration(params["model"])
    if "initialTurnsPage" in params:
        assert params["excludeTurns"] and params["initialTurnsPage"] == dict(
            limit=12, sortDirection="desc", itemsView="notLoaded")
        assert key == MAIN
        older = (ROOT / "child-declined").exists()
        result["initialTurnsPage"] = dict(data=[turn("t2", "interrupted")], nextCursor="older" if older else None)
        (ROOT / "initial-page").touch()
    return result


def workspace_policy(policy):
    # The native response serializes defaults, leaving explicit restrictions intact.
    return dict(type="workspaceWrite", networkAccess=False, writableRoots=[],
                excludeTmpdirEnvVar=False, excludeSlashTmp=False) | policy


def working_scope():
    # A model-only change must leave these effective settings unchanged.
    if (ROOT / "stop-case").exists():
        return dict(writableRoots=[str(PROJECT)], excludeTmpdirEnvVar=True, excludeSlashTmp=True)
    return {}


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


class Collaboration:
    """The peer only accepts the root and explicit operations exercised by the UI."""
    def __init__(self):
        self.goal = None
        self.changes = 0
        self.trust = False
        self.read = 0
        self.posts = 0
        self.project_hooks = 0

    def handle(self, method, params, rpc):
        if method == "thread/goal/get" and params.get("threadId") == MAIN:
            assert params == {"threadId": MAIN}
            emit(id=rpc, result=dict(goal=self.goal))
        elif method == "thread/goal/set":
            expected = [
                dict(objective="核对本周发布清单", status="active", tokenBudget=12000),
                dict(objective="核对本周发布清单与文档"),
                dict(tokenBudget=None), dict(status="paused"), dict(status="active")]
            update = expected[self.changes]
            assert params == dict(threadId=MAIN, origin="user", **update), params.keys()
            self.changes += 1
            if self.goal is None:
                self.goal = dict(threadId=MAIN, tokensUsed=320, timeUsedSeconds=12, createdAt=1)
            self.goal.update(update, updatedAt=1+self.changes)
            emit(id=rpc, result=dict(goal=self.goal))
            notify("thread/goal/updated", threadId=MAIN, turnId=None, goal=self.goal)
        elif method == "thread/goal/clear":
            assert self.changes == 5 and self.goal and params == dict(threadId=MAIN, origin="user")
            self.goal = None
            emit(id=rpc, result=dict(cleared=True))
            notify("thread/goal/cleared", threadId=MAIN)
            (ROOT / "goals-checked").touch()
        elif method == "thread/messageBoard/read":
            assert set(params) == {"threadId", "operation", "arguments"} and params["threadId"] == MAIN
            data = self.board(params["operation"], params["arguments"])
            emit(id=rpc, result=dict(result=data))
        elif method == "hooks/list" and "cwds" in params:
            assert set(params) == {"cwds"} and [Path(p) for p in params["cwds"]] == [ROOT / "spare"]
            self.project_hooks += 1
            assert self.project_hooks <= 2
            if self.project_hooks == 1:
                hold_reply("hooks-rename")
            else:
                assert (ROOT / "hooks-rename-released").exists()
                (ROOT / "hooks-reopened").touch()
            emit(id=rpc, result=dict(data=[dict(cwd=str(ROOT / "spare"), hooks=[], warnings=[], errors=[])]))
        elif method == "hooks/list":
            assert params == dict(threadId=MAIN)
            self.read += 1
            source = str(PROJECT / ".codex" / "hooks.json")
            hook = dict(key="fixture-private-key", eventName="stop", handlerType="command",
                        command="hidden-hook-command", matcher=None, timeoutSec=30, statusMessage=None,
                        additionalContextLimit=None, sourcePath=source, source="project", pluginId=None,
                        environmentId=None, displayOrder=0, enabled=True, isManaged=False,
                        currentHash="sha256:"+"a"*64, trustStatus="trusted" if self.trust else "modified")
            group = dict(cwd=str(PROJECT), hooks=[hook], warnings=[], errors=[])
            emit(id=rpc, result=dict(data=[group]))
            if self.read == 1:
                run = dict(id="run-1", eventName="stop", handlerType="command", executionMode="sync", scope="thread",
                           sourcePath=source, source="project", displayOrder=0, status="running",
                           statusMessage=None, startedAt=1000, completedAt=None, durationMs=None, entries=[])
                notify("hook/started", threadId=MAIN, turnId=None, run=run)
                run.update(status="blocked", completedAt=1011, durationMs=11,
                           entries=[dict(kind="feedback", text="hidden-hook-output")])
                notify("hook/completed", threadId=MAIN, turnId=None, run=run)
        elif method == "config/batchWrite" and any(e.get("keyPath") == "hooks.state" for e in params["edits"]):
            assert not self.trust and self.read >= 2 and (ROOT / "hook-confirmed-released").exists()
            assert params == dict(edits=[dict(keyPath="hooks.state", mergeStrategy="upsert",
                                              value={"fixture-private-key": {"trusted_hash":"sha256:"+"a"*64}})],
                                  reloadUserConfig=True)
            self.trust = True
            emit(id=rpc, result=dict(status="ok", version="2", filePath=str(ROOT / "config.toml"),
                                     overriddenMetadata=None))
            (ROOT / "hook-trusted").touch()
        else:
            return False
        return True

    def board(self, op, args):
        def page(results, cursor=None):
            return dict(results=results, n_returned=len(results), has_more=cursor is not None, next_cursor=cursor)
        topic = "14148d66-c3a6-4ae1-9c5f-072bfe8c2d00"
        msg = "6be82599-9262-4802-a40c-b4cb809c7a5a"
        meta = dict(message_id=msg, thread_id=topic, author="/editor", channel_name="release",
                    created_at="2026-01-01T12:00:00Z")
        body = "📌 核对 <b>发布说明</b>。"
        post = dict(**meta, text_preview=body[:4], n_chars=len(body), truncated=True)
        if op == "get_channels":
            assert args == {"limit":20}
            return page([dict(channel_name="release", message_count=2, description="本周发布记录",
                              created_by="/editor", created_at=meta["created_at"], last_message_id=msg)])
        if op == "list_threads":
            assert args == dict(limit=20, channel_name="release")
            return page([dict(root_post=post, thread_id=topic, reply_count=1, latest_reply=None,
                              last_activity_at=meta["created_at"])])
        if op == "read_thread":
            assert args == dict(limit=20, thread_id=topic)
            return dict(root_post=post, **page([]))
        if op == "read_post":
            start = (0, 0, 4, 4)[self.posts]
            assert args == dict(message_id=msg,offset_chars=start,limit_chars=4096)
            self.posts += 1
            if self.posts == 1:
                return dict(**meta,text="📌",n_chars=10,next_offset_chars=10)
            if self.posts == 2:
                assert (ROOT / "board-offset-released").exists()
            if self.posts == 3:
                return dict(**meta,text=body[start:-1],n_chars=len(body)-1,next_offset_chars=len(body)-1)
            if self.posts == 4:
                assert (ROOT / "board-total-released").exists()
            end = len(body) if start else 4
            return dict(**meta,text=body[start:end],n_chars=len(body),next_offset_chars=end)
        assert op == "search_posts" and self.posts == 4
        if args == dict(query="发布", limit=20):
            return page([post],"next-board")
        if args == dict(query="切换",limit=20):
            hold_reply("board-switch")
            return page([dict(post,text_preview="late-board-content")])
        assert args == dict(query="发布",limit=20,cursor="next-board")
        (ROOT / "board-read").touch()
        return page([dict(post,message_id="2e9bdaa3-4c04-4ea9-851b-cadec1c05034",
                          text_preview="发布已核对",n_chars=5,truncated=False)])


def serve():
    tools = Collaboration()
    restored = (ROOT / "other-created").exists()
    lost_file = ROOT / "lost-direct.json"
    lost = json.loads(lost_file.read_bytes()) if lost_file.exists() else None
    cold = (ROOT / "cold-recovery").exists() or lost is not None
    # Defer the first cold resume until the user has navigated A -> B -> A.
    pending_access = None
    returning_to_root = False
    pending_delete = (ROOT / "unknown-delete").exists()
    queue_burst = 0
    stop_case = (ROOT / "stop-case").exists()
    submission_case = (ROOT / "submission-case").exists()
    checking_spare = False
    detached_reads = set()
    retirement_reads = set()
    automatic = set()
    count = 0
    started = cold
    allowed = denied = stopped = renamed = deleted = False
    checked = set()
    plan = steered = removed = rejected = False
    transfer = None
    submitted = set()
    immediate = set()
    queue = lost["queue"] if lost else []
    skill_enabled = True
    edited = moves = marks = 0
    terminals = [dict(itemId=f"tool-{i}", processId=f"terminal-{i}", command=cmd, cwd=str(PROJECT),
                      osPid=None, cpuPercent=None, rssKb=None)
                 for i, cmd in enumerate(("本地文档预览", "整理静态资源"),1)]
    for line in sys.stdin.buffer:
        req = json.loads(line)
        method, rpc = req.get("method"), req.get("id")
        params = req.get("params", {})
        owner = params.get("threadId")
        if method in ("thread/start", "thread/resume", "thread/fork"):
            # Presence in the initial native catalog must not depend on selecting a skill.
            assert "dynamicTools" not in params
            config = params["config"]
            server = config["mcp_servers"]["rea"]
            assert server["enabled"] is True and server["required"] is False
            assert set(server["enabled_tools"]) == REA_TOOLS and len(server["enabled_tools"]) == len(REA_TOOLS)
            assert config["mcp_optional_startup_grace_ms"] == 0
        if checking_spare and owner:
            # The second removal can check metadata for empty-preview hints
            # from the former project, never load them or inspect their queues.
            assert method == "thread/read" and owner in (MAIN, OTHER, FORK), (method, owner)
            assert owner not in detached_reads and params == dict(threadId=owner, includeTurns=False)
            detached_reads.add(owner)
            emit(id=rpc, result=dict(thread=dict(thread(owner, False), projectId=None)))
            (ROOT / ("detached-read-" + owner)).touch()
            continue
        if cold:
            assert method not in ("thread/start", "turn/start", "turn/steer", "thread/queue/add",
                                  "thread/queue/delete", "thread/queue/start"), "unexpected automatic action on restart"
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
                emit(id="old-question",method="item/tool/requestUserInput",
                     params=dict(threadId=MAIN,turnId="t1",itemId="optional",isBlocking=False,questions=[
                         dict(id="opt",header="可选",question="需要补充说明吗？",options=[],isOther=True,isSecret=False)]))
                hold_reply("answer-held")
                notify("serverRequest/resolved",threadId=MAIN,requestId="old-question")
                notify("thread/status/changed", threadId=MAIN, status=dict(type="active",activeFlags=["waitingOnUserInput"]))
                emit(id="question", method="item/tool/requestUserInput",
                     params=dict(threadId=MAIN, turnId="t1", itemId="question-choice", isBlocking=True, questions=[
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
                notify("item/fileChange/patchUpdated",threadId=MAIN,turnId="t1",itemId="notes",changes=[
                    dict(path="docs/发布说明.md",kind=dict(type="update",move_path=None),diff="-草稿\n+待重新核对")])
                hold_reply("replace-diff")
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
        if method == "mcpServerStatus/list" and owner == MAIN and not (ROOT / "guide-start-released").exists():
            hold_reply("guide-start")
            # The failed lifecycle notification invalidates the in-flight
            # status query even if its successful reply arrives afterwards.
            notify("mcpServer/startupStatus/updated", threadId=owner, environmentId=None,
                   name="rea", status="failed", error="hidden-peer-diagnostic")
            assert handle_project(ROOT, req, emit)
            hold_reply("guide-failed")
            notify("mcpServer/startupStatus/updated", threadId=owner, environmentId=None, name="rea", status="ready")
            continue
        if method == "mcpServerStatus/list" and owner == MAIN and not (ROOT / "guide-partial-released").exists():
            # A connected peer missing the analysis tool is not ready, even
            # though all three guidance entries are present.
            assert params == dict(threadId=owner, serverName="rea", detail="toolsAndAuthOnly")
            hold_reply("guide-recheck")
            incomplete = {name: {"name": name} for name in sorted(REA_TOOLS - {"rea_inspect"})}
            row = dict(name="rea", environmentId=None, runtimeStatus="connected", tools=incomplete, toolsError=None)
            emit(id=rpc, result=dict(data=[row], nextCursor=None))
            hold_reply("guide-partial")
            notify("mcpServer/startupStatus/updated", threadId=owner, environmentId=None, name="rea", status="ready")
            continue
        if method == "mcpServerStatus/list" and owner in (CHILD, NESTED):
            assert params == dict(threadId=owner, serverName="rea", detail="toolsAndAuthOnly")
            # Each live child has its own native server inventory. The worker
            # has no REA registration and its nested agent cancelled startup.
            rows = [] if owner == CHILD else [dict(name="rea", environmentId=None,
                                                  runtimeStatus="cancelled", tools={}, toolsError=None)]
            (ROOT / ("guide-" + owner + "-queried")).touch()
            emit(id=rpc, result=dict(data=rows, nextCursor=None))
            continue
        if method == "thread/queue/list":
            assert owner and not params.get("cursor")
            if queue_burst == 1 and owner == MAIN:
                queue_burst = 2
                # The first read is still pending when the same native entry
                # changes back. All intervening notifications supersede it.
                for _ in range(12):
                    notify("thread/queue/changed", threadId=MAIN)
                emit(id=rpc, result=dict(data=queue, manualStart=False, nextCursor=None))
                queue[1]["input"][0]["text"] = STEER
                continue
            if (ROOT / "checking-removal").is_file():
                (ROOT / ("queue-checked-" + owner)).touch()
            if queue and not stop_case and not (ROOT / "queue-released").exists():
                hold_reply("queue")
            emit(id=rpc,result=dict(data=queue if owner == MAIN else [],manualStart=False,nextCursor=None))
            if owner == MAIN and returning_to_root and pending_access is not None:
                # The second read/goal/queue preflight has finished. Hold the
                # original RPC so the UI observes the pending state on return.
                hold_reply("resume-access")
                emit(id=pending_access[0], result=pending_access[1])
                pending_access = None
            if owner == MAIN and stop_case and count == 1 and queue and not (ROOT / "held-remove-released").exists():
                changing = not (ROOT / "held-start-released").exists()
                hold_reply("held-start" if changing else "held-remove")
                queue[0]["input"][0]["text"] = "队首临时变更。" if changing else AFTER_STOP
                notify("thread/queue/changed",threadId=MAIN)
            if (owner == MAIN and not pending_delete and not stop_case and len(queue) == 2 and
                    queue[1]["id"] == "to-steer" and not (ROOT / "held-edit-released").exists()):
                if not queue_burst:
                    hold_reply("queue-aba")
                    queue_burst = 1
                    queue[1]["input"][0]["text"] = "中间修订"
                    notify("thread/queue/changed",threadId=MAIN)
                    continue
                changing = not (ROOT / "held-guide-released").exists()
                hold_reply("held-guide" if changing else "held-edit")
                queue[1]["input"][0]["text"] = "待发内容已变。" if changing else STEER
                notify("thread/queue/changed",threadId=MAIN)
            if owner == MAIN and edited == 1 and not (ROOT / "stale-order-released").exists():
                hold_reply("stale-order")
                # Same IDs, text, skills and UI permissions, but a different native attachment.
                assert queue[0]["id"] == "queued-native" and queue[0]["input"][-1]["type"] == "mention"
                queue[0]["input"][-1]["path"] = "app://updated"
                notify("thread/queue/changed",threadId=MAIN)
            continue
        # Retiring a service must check both loaded threads and known empty
        # roots before removing its provider. This is not a history resume.
        if method == "thread/loaded/list" and stopped and not restored and (ROOT / "other-created").exists():
            assert params == {"limit": 100} and not retirement_reads and not (ROOT / "provider-in-use").exists()
            bindings = json.loads(BINDINGS.read_bytes())
            assert set(bindings) == {MAIN, FORK, OTHER}
            retirement_reads.update(bindings)
            emit(id=rpc,result=dict(data=[MAIN, FORK, OTHER],nextCursor=None))
            continue
        if tools.handle(method, params, rpc):
            continue
        if handle_project(ROOT,req,emit):
            continue
        if method == "initialize":
            assert params["capabilities"]["optOutNotificationMethods"] == ["turn/diff/updated"]
            emit(id=rpc, result=dict(userAgent="ui-workbench"))
        elif method == "initialized":
            continue
        elif method == "skills/list":
            if Path(params["cwds"][0]) == ROOT / "spare":
                emit(id=rpc, result=dict(data=[]))
                continue
            assert Path(params["cwds"][0]) == PROJECT
            skill = dict(name="summary", scope="repo", enabled=skill_enabled, path=str(SKILL), description="整理发布说明")
            emit(id=rpc, result=dict(data=[dict(cwd=str(PROJECT), skills=[skill], errors=[])]))
        elif method == "skills/config/write":
            assert stopped and not restored and params == dict(path=str(SKILL), enabled=not skill_enabled)
            gate = ROOT / ("enable-skill" if params["enabled"] else "disable-skill")
            assert not gate.exists()
            gate.touch()
            skill_enabled = params["enabled"]
            emit(id=rpc,result=dict(effectiveEnabled=skill_enabled))
        elif method == "permissionProfile/list":
            assert stopped and not restored and Path(params["cwd"]) == PROJECT
            if not (ROOT / "catalog-late-released").exists():
                hold_reply("catalog-late")
            emit(id=rpc,result=dict(data=[
                dict(id="build-review", description="自定义约束", allowed=True),
                dict(id=":danger-full-access", description="策略限制", allowed=False),
                dict(id=":workspace", description="项目内写入", allowed=True),
                dict(id=":read-only", description="仅读取", allowed=True)], nextCursor=None))
        elif method == "thread/readState/update":
            assert stopped and not restored and marks < 4 and owner == MAIN
            assert params == dict(threadId=MAIN, operation=dict(type="unread" if marks % 2 == 0 else "read"),
                                  expectedRevision=f"seen-{marks}")
            marks += 1
            state = read_state(owner,marks)
            notify("thread/readState/changed", threadId=MAIN, readState=state)
            if marks == 4:
                (ROOT / "read-marked").touch()
            emit(id=rpc,result=dict(readState=state))
        elif method == "thread/searchOccurrences":
            assert owner == MAIN and stopped and not restored
            if params["searchTerm"] == "变更条目":
                first = int(params.get("cursor","match-0").removeprefix("match-"))
                assert first in range(0,101,20) and params["limit"] == 20
                last = min(first+params["limit"],101)
                matches = [dict(turnId=f"t{i}",itemId=f"a{i}",snippet=f"变更条目 {i}。",
                                snippetMatchRange=dict(start=0,end=4),turnCursor="older")
                           for i in range(first+1,last+1)]
                emit(id=rpc,result=dict(data=matches,nextCursor=f"match-{last}" if last < 101 else None))
                continue
            if params["searchTerm"] == "请检查权限":
                assert params["limit"] > 0 and "cursor" not in params
                emit(id=rpc,result=dict(data=[dict(turnId="early",itemId="earlier-answer",snippet="📎 请检查权限。",
                    snippetMatchRange=dict(start=3,end=8),turnCursor="markdown-location")],nextCursor=None))
                continue
            assert params["searchTerm"] == "标签筛选"
            assert params["limit"] > 0 and "cursor" not in params
            (ROOT / "body-found").touch()
            emit(id=rpc,result=dict(data=[dict(turnId="t1",itemId="answer",snippet="新增标签筛选，查找常用笔记更方便。",
                snippetMatchRange=dict(start=2,end=6),turnCursor="hit-location")],nextCursor=None))
        elif method == "thread/backgroundTerminals/list":
            assert stopped and not restored and params == dict(threadId=MAIN)
            emit(id=rpc,result=dict(data=terminals,nextCursor=None))
        elif method == "thread/backgroundTerminals/terminate":
            assert stopped and not restored and len(terminals) == 2
            assert params == dict(threadId=MAIN,processId="terminal-2")
            terminals.pop()
            (ROOT / "terminal-ended").touch()
            emit(id=rpc,result=dict(terminated=True))
        elif method == "thread/backgroundTerminals/clean":
            assert stopped and not restored and len(terminals) == 1 and params == dict(threadId=MAIN)
            terminals.clear()
            (ROOT / "terminals-cleaned").touch()
            emit(id=rpc,result={})
        elif method == "thread/list":
            if params.get("useStateDbOnly") and "cwd" not in params and (
                    params.get("projectId") is not None or "ancestorThreadId" in params):
                assert restored and deleted
                ancestor = params.get("ancestorThreadId")
                if ancestor:
                    assert not checking_spare and ancestor in (MAIN, OTHER, FORK)
                    keys = [CHILD, NESTED] if ancestor == MAIN else []
                elif params["projectId"] == project_id(ROOT, PROJECT):
                    (ROOT / "checking-removal").touch()
                    keys = [MAIN, OTHER, FORK]
                else:
                    assert params["projectId"] == project_id(ROOT, ROOT / "spare")
                    assert project_id(ROOT, PROJECT) is None and (ROOT / "retired-spare").is_dir()
                    checking_spare = True
                    keys = []
                if params.get("archived"):
                    keys = []
                emit(id=rpc, result=dict(data=[thread(k, False) for k in keys], nextCursor=None))
                continue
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
                if ancestor == MAIN and (restored or denied or cold):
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
            rows = [thread(MAIN, not cold)] if started else []
            if restored:
                rows = [thread(OTHER, False), thread(MAIN, False)]
            if (ROOT / "forked").is_file():
                rows.append(thread(FORK, False))
            emit(id=rpc, result=dict(data=rows, nextCursor=None,
                                     readStates={row["id"]:read_state(row["id"],marks) for row in rows}))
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
            if lost and lost["queue"]:
                assert method == "thread/resume" and owner == MAIN and (ROOT / "explicit-resume-released").exists()
                assert not (ROOT / "explicit-resumed").exists()
                (ROOT / "explicit-resumed").touch()
            if (ROOT / "noncurrent-released").exists():
                assert (ROOT / "select-parent-released").exists(), "context menu resumed another thread"
            if restored and method == "thread/resume":
                assert owner == MAIN and (ROOT / "access-released").is_file()
                assert not (ROOT / "resume-waiting").exists(), "duplicate cold resume during A -> B -> A"
                assert Path(params["cwd"]) == PROJECT and params["model"] == "fixture-model"
                assert params["approvalPolicy"] == "never" and params["sandbox"] == "danger-full-access"
                pending_access = (rpc, thread_result(MAIN, params))
                (ROOT / "resume-waiting").touch()
                continue
            assert Path(params["cwd"]) == PROJECT and params["approvalPolicy"] == "on-request"
            assert params["sandbox"] == "workspace-write"
            provider = params["modelProvider"]
            base = params["config"]["model_providers"][provider]["base_url"]
            if params["model"] == "fixture-other":
                assert method == "thread/start" and not restored and stopped and (ROOT / "verified").is_file()
                assert base == "http://127.0.0.1:9/other" and not (ROOT / "other-created").exists()
                preferences = json.loads((ROOT / "profile/thread-preferences.json").read_bytes())
                grants = preferences["fullAccess"]
                assert set(grants) == {MAIN} and len(grants[MAIN]) == 64 and bytes.fromhex(grants[MAIN]).hex() == grants[MAIN]
                (ROOT / "other-created").touch()
                emit(id=rpc, result=thread_result(OTHER, params))
                continue
            assert params["model"] == "fixture-model" and base == "http://127.0.0.1:9/chosen"
            if restored:
                assert method == "thread/start" and not started
                assert "fullAccess" not in json.loads((ROOT / "profile/thread-preferences.json").read_bytes())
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
            if "permissions" in params or ("sandboxPolicy" in params and (ROOT / "custom-selected").exists()
                                           and not (ROOT / "custom-reset").exists()):
                assert stopped and not restored and owner == MAIN and params["approvalPolicy"] == "on-request"
                if "permissions" in params:
                    assert params["permissions"] == "build-review" and "sandboxPolicy" not in params
                    assert not (ROOT / "custom-selected").exists()
                    (ROOT / "custom-selected").touch()
                    profile = dict(id="build-review")
                    policy = dict(type="readOnly",networkAccess=True)
                else:
                    assert params["sandboxPolicy"] == dict(type="workspaceWrite",networkAccess=False)
                    (ROOT / "custom-reset").touch()
                    profile = None
                    policy = workspace_policy(params["sandboxPolicy"])
                emit(id=rpc, result={})
                notify("thread/settings/updated", threadId=MAIN, threadSettings=dict(
                    cwd=str(PROJECT), approvalPolicy="on-request", approvalsReviewer="user",
                    activePermissionProfile=profile, sandboxPolicy=policy,
                    model="fixture-model", modelProvider=thread(MAIN)["modelProvider"],collaborationMode=collaboration("fixture-model")))
                continue
            if "model" in params:
                assert stop_case and count == 0 and not (ROOT / "model-changed").exists()
                assert params == dict(threadId=MAIN, model="fixture-model-v2")
                emit(id=rpc, result={})
                hold_reply("model-change")
                notify("thread/settings/updated", threadId=MAIN, threadSettings=dict(
                    cwd=str(PROJECT), approvalPolicy="on-request", approvalsReviewer="user", sandboxPolicy=workspace_policy(working_scope()),
                    model=params["model"], modelProvider=thread(MAIN)["modelProvider"], collaborationMode=collaboration(params["model"])))
                (ROOT / "model-changed").touch()
                continue
            if "sandboxPolicy" in params:
                assert owner == MAIN and "collaborationMode" not in params
                if restored:
                    assert (ROOT / "resume-access-released").is_file() and not (ROOT / "revoked").exists()
                    assert params["sandboxPolicy"] == dict(type="workspaceWrite", networkAccess=False)
                    assert params["approvalPolicy"] == "on-request"
                    (ROOT / "revoked").touch()
                else:
                    assert stopped and (ROOT / "forked").is_file() and not (ROOT / "access-pending").exists()
                    assert params["sandboxPolicy"] == dict(type="dangerFullAccess")
                    assert params["approvalPolicy"] == "never"
                emit(id=rpc, result={})
                if not restored:
                    # The update RPC alone does not attest the effective settings.
                    hold_reply("access")
                    assert "fullAccess" not in json.loads((ROOT / "profile/thread-preferences.json").read_bytes())
                notify("thread/settings/updated", threadId=MAIN, threadSettings=dict(
                    cwd=str(PROJECT), approvalPolicy=params["approvalPolicy"], approvalsReviewer="user",
                    sandboxPolicy=workspace_policy(params["sandboxPolicy"]) if restored else params["sandboxPolicy"],
                    model="fixture-model", modelProvider=thread(MAIN)["modelProvider"],collaborationMode=collaboration("fixture-model")))
                continue
            assert owner == MAIN and count == 1 and denied and not plan
            mode = params["collaborationMode"]
            assert set(params) == {"threadId", "collaborationMode"}
            assert mode["mode"] == "plan" and mode["settings"]["model"] == "fixture-model"
            assert mode["settings"]["developer_instructions"] is None and "reasoning_effort" in mode["settings"]
            plan = True
            (ROOT / "mode-plan").touch()
            emit(id=rpc,result={})
            notify("thread/settings/updated",threadId=MAIN,threadSettings=dict(
                cwd=str(PROJECT),approvalPolicy="on-request",approvalsReviewer="auto_review",sandboxPolicy=workspace_policy(working_scope()),
                model="fixture-model",modelProvider=thread(MAIN)["modelProvider"],collaborationMode=mode))
        elif method == "thread/queue/add" and count < 2 and not stopped:
            assert plan == (count == 1)
            assert owner == MAIN and started and count < 2 and (count == 0 or denied)
            assert set(params) == {"threadId", "clientUserMessageId", "input"}
            message = params["clientUserMessageId"]
            assert message.strip() and message not in automatic
            automatic.add(message)
            count += 1
            key = f"t{count}"
            user = dict(items(key)[0],clientId=message)
            assert params["input"] == user["content"]
            if stop_case:
                assert (ROOT / "model-changed").is_file()
            if submission_case:
                assert count == 1
                lost_file.write_text(json.dumps(dict(clientId=message, input=params["input"], queue=[])), encoding="ascii")
                # Another client has sent the identical text. This cannot acknowledge our submission.
                notify("turn/started",threadId=MAIN,turn=turn("unrelated","inProgress"))
                notify("item/completed",threadId=MAIN,turnId="unrelated",
                       item=dict(user,id="remote",clientId="other-client"))
                continue
            live = turn(key, "inProgress")
            accepted = dict(id="auto-"+key, clientUserMessageId=message, input=params["input"])
            emit(id=rpc, result=dict(queuedSubmission=accepted))
            notify("thread/queue/changed", threadId=MAIN)
            notify("turn/started", threadId=MAIN, turn=live)
            if count == 1:
                hold_reply("receipt")
            notify("item/completed", threadId=MAIN, turnId=key, item=user)
            if stop_case:
                continue
            if count == 1:
                notify("model/rerouted",threadId=MAIN,turnId=key,fromModel="fixture-model",
                       toModel="actual-model",reason="highRiskCyberActivity")
                notify("item/reasoning/summaryTextDelta", threadId=MAIN, turnId=key, itemId="reason", delta="正在核对")
                notify("item/reasoning/textDelta", threadId=MAIN, turnId=key, itemId="reason", delta="not-public-fixture")
                hold_reply("thinking")
                notify("item/completed", threadId=MAIN, turnId=key, item=items(key)[1])
                notify("turn/plan/updated", threadId=MAIN, turnId=key, explanation="已整理最近三次提交。",
                       plan=[dict(step="检查工作区变化", status="inProgress")])
                notify("item/started", threadId=MAIN, turnId=key,
                       item=dict(id="status", type="commandExecution", command="git status --short", status="inProgress"))
                notify("modelProvider/authRecoveryStarted",threadId=MAIN,turnId=key)
                hold_reply("auth-recovery")
                notify("modelProvider/authRecoveryCompleted",threadId=MAIN,turnId=key)
                notify("item/autoApprovalReview/started",threadId=MAIN,turnId=key,reviewId="review-one")
                hold_reply("auto-review")
                notify("item/autoApprovalReview/completed",threadId=MAIN,turnId=key,reviewId="review-one")
                emit(id="old-approval",method="item/commandExecution/requestApproval",
                     params=dict(threadId=MAIN,turnId=key,itemId="old-list",command="git status --short",
                                 cwd=str(PROJECT),availableDecisions=["accept","decline","cancel"]))
                hold_reply("approve-held")
                notify("serverRequest/resolved",threadId=MAIN,requestId="old-approval")
                emit(id=7, method="item/commandExecution/requestApproval",
                     params=dict(threadId=MAIN, turnId=key, itemId="log", command=COMMAND, cwd=str(PROJECT),
                                 availableDecisions=["accept","decline","cancel"]))
            else:
                notify("model/rerouted",threadId=MAIN,turnId="t1",fromModel="fixture-model",
                       toModel="late-model",reason="highRiskCyberActivity")
                notify("item/completed",threadId=MAIN,turnId=key,item=items("t2")[3])
                notify("item/started",threadId=MAIN,turnId=key,item=dict(id="proposal",type="plan",text=""))
                notify("item/plan/delta",threadId=MAIN,turnId=key,itemId="proposal",delta="先梳理接口与行为变化")
        elif method == "turn/steer" and transfer is None:
            assert owner == MAIN and count == 2 and not stopped and len(submitted) == 1
            assert len(queue) == 1 and queue[0]["id"] == "queued-native"
            sequence = len(immediate)
            message = params["clientUserMessageId"]
            assert message and message not in immediate and message not in submitted
            expected = [dict(type="text", text=DIRECT[sequence])]
            if sequence == 1:
                expected.append(dict(type="skill", name="summary", path=str(SKILL)))
            assert params == dict(threadId=MAIN, expectedTurnId="t2", input=expected, clientUserMessageId=message)
            immediate.add(message)
            if sequence == 0:
                hold_reply("immediate")
            if sequence == 1 and (ROOT / "direct-interrupt").exists():
                # The peer accepted the input, but neither its reply nor the item reaches Qt.
                lost_file.write_text(json.dumps(dict(clientId=message, input=expected, queue=queue)), encoding="ascii")
                (ROOT / "direct-received").touch()
                continue
            if sequence == 2:
                emit(id=rpc, error=dict(code=-32602, message="private-direct-rejection"))
                (ROOT / "immediate-declined").touch()
                continue
            emit(id=rpc, result=dict(turnId="t2"))
            notify("item/completed", threadId=MAIN, turnId="t2",
                   item=dict(id="direct-" + str(sequence), clientId=message, type="userMessage", content=expected))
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
            hold_reply("steer-receipt")
            notify("item/completed",threadId=MAIN,turnId="t2",
                   item=dict(items("t2")[1],clientId=pending["clientUserMessageId"]))
            notify("item/completed",threadId=MAIN,turnId="t2",item=items("t2")[2])
        elif method == "thread/queue/add" and stop_case:
            assert owner == MAIN and stopped and not queue
            message = params["clientUserMessageId"]
            assert message.strip() and message not in automatic and count in (1, 2, 3)
            assert params["input"] == [dict(type="text",text=(AFTER_STOP, AFTER_ADVANCE, PROBE)[count-1])]
            automatic.add(message)
            queue.append(dict(id="wait-"+str(count), clientUserMessageId=message, input=params["input"]))
            notify("thread/queue/changed",threadId=MAIN)
            emit(id=rpc,result=dict(queuedSubmission=queue[0]))
            if count == 2:
                hold_reply("advance")
                notify("turn/completed",threadId=MAIN,turn=turn("t2","completed"))
                count = 3
                entry = queue.pop()
                notify("thread/queue/changed",threadId=MAIN)
                notify("turn/started",threadId=MAIN,turn=turn("t3","inProgress"))
                notify("item/completed",threadId=MAIN,turnId="t3",item=dict(
                    type="userMessage",id="third",clientId=message,content=entry["input"]))
            elif count == 3:
                (ROOT / "stale-stop-protected").touch()
        elif method == "thread/queue/start":
            assert stop_case and count == 1 and stopped and len(queue) == 1
            assert params == dict(threadId=MAIN, queuedSubmissionId="wait-1")
            assert (ROOT / "allow-start-released").exists(), "pending message started without user confirmation"
            count = 2
            entry = queue.pop()
            live = turn("t2","inProgress")
            emit(id=rpc,result=dict(turn=live))
            notify("thread/queue/changed",threadId=MAIN)
            notify("turn/started",threadId=MAIN,turn=live)
            notify("item/completed",threadId=MAIN,turnId="t2",item=dict(
                type="userMessage",id="started",clientId=entry["clientUserMessageId"],content=entry["input"]))
        elif method == "thread/queue/add":
            assert count == 2 and not removed and owner == MAIN
            message = params["clientUserMessageId"]
            assert message.strip() and message not in submitted and message not in automatic
            submitted.add(message)
            if not queue:
                assert len(submitted) == 1 and params["input"] == [dict(type="text",text=LATER)]
                key = "queued-native"
            elif not steered:
                assert len(immediate) == len(DIRECT) and len(submitted) == 2 and params["input"] == items("t2")[1]["content"]
                key = "to-steer"
                hold_reply("edit")
            else:
                assert not rejected and len(submitted) == 3 and params["input"] == [dict(type="text",text=RECOVER)]
                key = "to-recover"
            queue.append(dict(id=key,input=params["input"],clientUserMessageId=message,responsesapiClientMetadata=None))
            notify("thread/queue/changed",threadId=MAIN)
            emit(id=rpc,result=dict(queuedSubmission=queue[-1]))
        elif method == "thread/queue/update":
            assert not pending_delete and count == 2 and len(queue) == 2 and edited < 3
            assert queue[1]["id"] == "to-steer" and not moves
            expected = items("t2")[1]["content"]
            expected[0]["text"] = ("不要保存", EDITED, STEER)[edited]
            assert params == dict(threadId=MAIN,queuedSubmissionId="to-steer",input=expected)
            edited += 1
            if edited == 1:
                queue[0]["input"].append(dict(type="mention",name="notes",path="app://original"))
                emit(id=rpc,error=dict(code=-32602,message="private-queue-refusal"))
                continue
            if edited == 2:
                assert queue[0]["input"].pop()["path"] == "app://updated"
            queue[1]["input"] = expected
            notify("thread/queue/changed",threadId=MAIN)
            emit(id=rpc,result=dict(queuedSubmission=queue[1]))
        elif method == "thread/queue/reorder":
            assert not pending_delete and count == 2 and len(queue) == 2 and edited == 3 and moves < 2
            assert params == dict(threadId=MAIN,queuedSubmissionIds=[entry["id"] for entry in reversed(queue)])
            queue.reverse()
            moves += 1
            if moves == 2:
                (ROOT / "queue-edited").touch()
            emit(id=rpc,result={})
            notify("thread/queue/changed",threadId=MAIN)
        elif method == "thread/queue/delete":
            assert transfer is None and params == dict(threadId=MAIN,queuedSubmissionId=queue[-1]["id"])
            if not pending_delete:
                assert moves == 2 and edited == 3
            if len(queue) == 2:
                (ROOT / "transfer-started").touch()
                transfer = queue.pop()
                if pending_delete and transfer["id"] == "to-recover":
                    (ROOT / "lost-reply").touch()
                    emit(id=rpc,error=dict(code=-32000,message="fixture uncertain result"))
                    notify("thread/queue/changed", threadId=MAIN)
                    continue
            else:
                assert rejected and queue.pop()["id"] == "queued-native"
                removed = True
            emit(id=rpc,result=dict(deleted=True))
            notify("thread/queue/changed",threadId=MAIN)
        elif method == "turn/interrupt":
            if stop_case:
                assert count == 1 and not stopped and params == dict(threadId=MAIN,turnId="t1")
                stopped = True
                emit(id=rpc, result={})
                notify("turn/completed", threadId=MAIN, turn=turn("t1","interrupted"))
                continue
            assert count == 2 and not stopped and owner == MAIN and params["turnId"] == "t2"
            assert steered and rejected and removed and not queue and len(submitted) == 3
            stopped = True
            emit(id=rpc, result={})
            notify("thread/status/changed", threadId=CHILD, status=dict(type="idle"))
            emit(id="child-permission", method="item/fileChange/requestApproval",
                 params=dict(threadId=CHILD, turnId="review", itemId="edit", reason="子线程申请修改文件"))
            notify("turn/completed", threadId=MAIN, turn=turn("t2", "interrupted"))
            notify("thread/readState/changed",threadId=MAIN,readState=read_state(MAIN,marks))
        elif method == "thread/read":
            assert params == dict(threadId=owner, includeTurns=False)
            if retirement_reads:
                assert owner in retirement_reads, "unexpected or repeated service reference check"
                retirement_reads.remove(owner)
                emit(id=rpc, result=dict(thread=thread(owner),readState=read_state(owner,marks)))
                if owner == OTHER:
                    # All other roots use the retained service. Stop checking
                    # as soon as the removed service is known to be in use.
                    retirement_reads.clear()
                    (ROOT / "provider-in-use").touch()
                continue
            assert (restored and owner in (MAIN, OTHER)) or (stopped and owner in (MAIN, CHILD, NESTED)) or (
                cold and owner in (MAIN, CHILD)), (owner, count, restored, stopped, cold, renamed, deleted)
            if owner == MAIN and pending_access is not None:
                returning_to_root = True
            if owner == MAIN and not restored and not cold and not (ROOT / "nested-finished").exists():
                notify("turn/completed", threadId=NESTED, turn=turn("inspect", "completed"))
                (ROOT / "nested-finished").touch()
            emit(id=rpc, result=dict(thread=thread(owner, False),readState=read_state(owner,marks)))
        elif method == "thread/turns/list":
            if params.get("cursor") in ("hit-location","markdown-location"):
                assert stopped and owner == MAIN and params["limit"] == 1 and params["itemsView"] == "notLoaded"
                assert params["sortDirection"] == "desc"
                anchor = "t1" if params["cursor"] == "hit-location" else "early"
                (ROOT / ("hit-anchor-" + anchor)).touch()
                emit(id=rpc, result=dict(data=[turn(anchor, "completed")], nextCursor=None))
                continue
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
                emit(id=rpc, result=dict(data=[turn("t2", "interrupted")] if stopped or restored or cold else [],
                                        nextCursor="older" if stopped or restored else None))
        elif method == "thread/items/read":
            if params == dict(threadId=MAIN, turnId="t1", itemIds=["answer"]):
                assert (ROOT / "hit-anchor-t1").exists() and not (ROOT / "hit-located").exists()
                (ROOT / "hit-located").touch()
                emit(id=rpc,result=dict(data=[dict(turnId="t1",item=items("t1")[-1],startedAtMs=100,completedAtMs=110)]))
                continue
            if params == dict(threadId=MAIN,turnId="early",itemIds=["earlier-answer"]):
                assert (ROOT / "hit-anchor-early").exists() and not (ROOT / "markdown-located").exists()
                (ROOT / "markdown-located").touch()
                item = dict(id="earlier-answer",type="agentMessage",text="📎 请**检查**权限。\n\n📎 请**检查**权限。")
                emit(id=rpc,result=dict(data=[dict(turnId="early",item=item,startedAtMs=1,completedAtMs=2)]))
                continue
            assert params == dict(threadId=MAIN, turnId="t1", itemIds=["log"])
            assert (ROOT / "allow-output-released").exists() and not (ROOT / "output-requested").exists()
            (ROOT / "output-requested").touch()
            hold_reply("output")
            emit(id=rpc,result=dict(data=[dict(turnId="t1",item=items("t1")[2],startedAtMs=100,completedAtMs=110)]))
        elif method == "thread/items/list":
            assert params["deferOutput"] == dict(commandExecution=True, mcpToolCall=True)
            key = params["turnId"]
            assert owner == {"review": CHILD, "old-service": OTHER, "inspect": NESTED}.get(key, MAIN)
            if key == "inspect":
                notify("turn/plan/updated", threadId=owner, turnId=key,
                       explanation="已定位到光标跳动的修复记录，正在核对涉及的文件和版本。",
                       plan=[dict(step="核对编辑器改动并整理发布说明", status="inProgress")])
            entries = items(key)
            if lost and key == "t2":
                entries = [entries[0]]
                if not submission_case:
                    entries.append(dict(id="direct-0", type="userMessage", content=[dict(type="text", text=DIRECT[0])]))
                if (ROOT / "direct-recorded").exists():
                    entries.append(dict(id="direct-1", type="userMessage", content=lost["input"],
                                        clientId=lost["clientId"]))
                (ROOT / "direct-history").touch()
            rows = [dict(turnId=key, item=entry, startedAtMs=100, completedAtMs=None if key=="inspect" else 110)
                    for entry in entries]
            if key == "t1":
                rows[2]["outputDeferred"] = True
                rows[2]["item"]["aggregatedOutput"] = None
            emit(id=rpc, result=dict(data=rows, nextCursor=None))
        else:
            raise AssertionError(method)


if __name__ == "__main__":
    try:
        serve()
    except Exception:
        (ROOT / "server-failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        raise
