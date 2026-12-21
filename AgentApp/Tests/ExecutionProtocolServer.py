"""Controlled stdio app-server for the project execution test. All dynamic calls target the actual Qt host."""
import hashlib
import importlib.util
from concurrent.futures import ThreadPoolExecutor
import itertools
import json
import os
from pathlib import Path
import shlex
import sys
import threading
import time
import traceback
from NativeToolsFixture import actor_for, catalog, host_state, local_shell, native_item, projected_menu
from TicketSandboxFixture import filesystem_path
from NativeHistoryFixture import NativeHistory, PAGES

integrity_fixture = os.getenv("AGENT_TICKET_INTEGRITY")
corrupt_fixture = os.getenv("AGENT_CORRUPT_COLLABORATION")
requirement_dispatch = os.getenv("AGENT_PROTOCOL_CASE") == "requirement-dispatch"
verification_ticket = os.getenv("AGENT_PROTOCOL_CASE") == "verification-ticket"
missing_fact = os.getenv("AGENT_MISSING_FACT") if os.getenv("AGENT_DIRECT_WORKFLOW") == "acceptance" else None
verification_direct = os.getenv("AGENT_DIRECT_WORKFLOW") == "verify"
verification_request = ("只运行本项目的单元测试，详见 README.md" if os.getenv("AGENT_VERIFY_REFERENCE")
                        else "运行已有测试，禁止修改代码")
read_only = os.getenv("AGENT_DIRECT_WORKFLOW") == "read-only"
mixed_question = os.getenv("AGENT_DIRECT_WORKFLOW") == "mixed-question"
native_skills = os.getenv("AGENT_PROTOCOL_CASE") == "native-skills"
skill_reads = 0
first_grant = None
pending_probe = None
history_pages = os.getenv("AGENT_PROTOCOL_CASE") == "history-pages"
spec_phase = os.getenv("AGENT_SPEC_PHASE")
scripted_turns = corrupt_fixture or integrity_fixture or os.getenv("AGENT_OUTPUT_LIMIT_CASE")
if corrupt_fixture:
    from CheckCorruptCollaboration import exercise_turn
elif integrity_fixture:
    from CheckTicketIntegrity import exercise_turn
elif scripted_turns:
    from CheckOutputLimitRecovery import exercise_turn

root = Path(os.environ["AGENT_PROTOCOL_DIR"])
mapped_phase = (root / "mapped-phase").read_text(encoding="ascii") if (root / "mapped-phase").is_file() else ""
from NativeQueueFixture import NativeQueue, UnavailableQueue
history = NativeHistory(root)
sys.stdin.reconfigure(encoding="utf-8")
sys.stdout.reconfigure(encoding="utf-8")
stdio_lock = threading.Lock()
numbers = itertools.count()
actors = {}
cache = root / "native-functions.json"
definitions = json.loads(cache.read_bytes()) if cache.exists() else {}
dynamic = {}
queue = NativeQueue(root, actors, dynamic)
replies = {}
turns = {}
stop = {}
policies = {}
trace_prompts = {}
replay_topology = bool(os.getenv("AGENT_OUTPUT_TOPOLOGY_RECOVERY"))
replay_title = os.getenv("AGENT_OUTPUT_TOPOLOGY_RECOVERY") == "title"
layout_case = os.getenv("AGENT_OUTPUT_LAYOUT_CASE")
output_budget = Path(os.getenv("AGENT_PROTOCOL_PROFILE") or root / "profile") / "budget"
assert Path(os.environ["CODEX_HOME"]).samefile(output_budget.parent / "codex")
assert os.environ["GAMESPROUT_CODEX_QUEUE_MODE"] == "manual"
assert not {"CODEX_SQLITE_HOME", "CODEX_EXEC_SERVER_NOISE_ENVIRONMENT_ID"}.intersection(os.environ)
assert not any(k.startswith("AGENTAPP_") for k in os.environ)
layout_prompt = ("调整一下，拓扑图在屏幕左边，点击具体的，在右边显示策划案 \n"
                 "还有你这个策划案逆向的也太简单了吧，不够系统不够精细")
output_prompts = {
    "请用命令把项目文件列表导出为 清单.txt。": "outputCommand",
    "请把报告保存到 Common/报告.md。": "outputExplicit",
    "请导出摘要。": "outputDefault",
    "能否给我一个设计图（连连看那种），我能看到各个模块之间的关联，然后点进去就是具体的策划案": "outputMap",
    "我要的是你这种连连看吗？？ 我要的是关系拓扑图": "outputTopology",
    "你还是没明白我的意思，我需要你重塑整个策划案，方便我们完整的使用我们的引擎，全部重新开发一遍，你这杨的案子  我们怎么重新开发": "outputRewrite",
    layout_prompt: "outputLayout",
    layout_prompt + "\n": "outputLayout",
    "我要你出完整的策划案，用html格式，方便我能看懂你逆向出来成果，你可以把我当作一个策划": "outputUnfinished",
    "刚出错了，你继续": "outputHtml",
    "继续": "outputTopology" if replay_topology else "outputLayout" if layout_case == "retry" else "outputRestored",
    "帮我整理一下这次的工作成果。": "outputReset",
} if os.getenv("AGENT_PROTOCOL_CASE") == "output-routing" else {}
bound_documents = {"outputMap", "outputTopology", "outputLayout", "outputRewrite"}
required_parts = bound_documents | {"outputRestored", "outputUnfinished", "outputHtml"}


def send(obj):
    with stdio_lock:
        print(json.dumps(obj), flush=True)


def mark(name, text=""):
    (root / name).write_text(text, encoding="utf-8")


def skill_items(inputs, label):
    return [dict(type="userMessage",id="user",content=inputs),
            dict(type="agentMessage",id="reply",text="answer-"+label)]


def report_failure(kind, error, trace):
    detail = "".join(traceback.format_exception(kind, error, trace))
    with (root / "protocol-failure").open("a", encoding="utf-8") as log:
        print(detail[-3000:], file=log, flush=True)


sys.excepthook = report_failure
threading.excepthook = lambda args: report_failure(args.exc_type, args.exc_value, args.exc_traceback)


def trace_instructions(method, **fields):
    with (root / "instruction-trace.jsonl").open("a", encoding="utf-8") as trace:
        print(json.dumps({"method": method, **fields}), file=trace)


def wait(name):
    deadline = time.monotonic() + 40
    while not (root / name).exists():
        if time.monotonic() > deadline:
            raise TimeoutError(name)
        time.sleep(.02)


def tool(thread, turn, call, name, arguments, sent=None, *, cancel=None, size=None, **extra):
    key = "native-tool-" + str(next(numbers))
    ready = replies[key] = threading.Event()
    params = dict(threadId=thread, turnId=turn, callId=call, tool=name, arguments=arguments, **extra)
    if size:
        params["padding"] = ""
        def byte_size():
            return len(json.dumps(params, separators=(",",":"), ensure_ascii=False).encode())
        params["padding"] = " " * (size - byte_size())
        assert byte_size() == size
    started = time.monotonic()
    def stage(event):
        if os.getenv("AGENT_VERIFY_ISOLATED_EXEC")=="1":
            with (root/"isolation-stages.jsonl").open("a",encoding="utf-8") as log:
                print(json.dumps(dict(call=call, name=name, phase=event,
                                      elapsed_ms=round((time.monotonic()-started)*1000))),file=log)
    stage("request")
    send({"id":key, "method":"item/tool/call", "params":params})
    if sent:
        mark(sent)
    if cancel:
        cancel(lambda: send(dict(method="serverRequest/resolved",params=dict(threadId=thread,requestId=key))))
        assert not replies.pop(key).is_set(), "cancelled call replied"
        return
    assert ready.wait(45), (thread, turn, call, "missing dynamic result")
    stage("reply")
    result = replies.pop(key).result
    item, = result["contentItems"]
    assert item["type"] == "inputText" and isinstance(result["success"],bool), result
    assert item["text"] or result["success"], (name, result)
    return result


def menu(thread, turn=None):
    if thread in dynamic:
        return dynamic[thread]
    declarations = definitions
    if not declarations:
        # A test can start from an existing thread with no prior thread/start
        # on this peer. Offer both allowed and forbidden names to the real
        # relay. Assert actual dynamic schemas separately on every new thread.
        assert thread == "thread-b" and output_prompts, thread
        names = ("read_file","edit_file","create_file","export_command","delegate_tasks",
                 "collaboration_request","run_isolated_command","run_project_command",
                 "ticket_create_file","ticket_apply_patch","update_plan")
        declarations = {n:dict(name=n,type="function",description=n,inputSchema={"type":"object","properties":{}})
                        for n in names}
    return projected_menu(output_budget.parent, thread, declarations, turn)


def tool_result(thread, turn, call, name, arguments, *, expect_error=False):
    reply = tool(thread, turn, call, name, arguments)
    assert reply["success"] != expect_error, (name, call, reply)
    if expect_error:
        return reply["contentItems"][0]["text"]
    return json.loads(reply["contentItems"][0]["text"])


def check_file_permissions(thread, turn, writable):
    if thread in dynamic:
        assert not writable and set(dynamic[thread]) == {"read_file","list_directory","search_text"}
        tools = dynamic[thread]
    else:
        tools = menu(thread)
        assert "read_file" in tools
    for name, args in (("create_file", {"path": "forbidden.txt", "content": "denied"}),
                       ("edit_file", {"path": "proof.txt", "old_text": "proof", "new_text": "denied"})):
        if writable:
            assert name in tools, (name, list(tools))
        else:
            assert name not in tools, (thread, name)
            assert not tool(thread,turn,"deny-" + name,name,args)["success"]


def html_opening():
    css = "".join(f".card-{i}{{padding:{i%8}px;color:#274032}}\n" for i in range(240))
    opening = '<!doctype html>\r\n<html lang="zh"><head><style>' + css + '</style></head><body>\n'
    return opening.ljust(32766) + "🌱"


def output_html(thread, turn):
    target = root / "p/Output/plan.html"
    path = "@output/plan.html"
    # The previous turn used this same path and stopped after part 1.
    error = tool_result(thread, turn, "html-orphan", "create_file",
                        {"path":path, "content":"stale tail", "part":1, "final":True}, expect_error=True)
    assert json.loads(error)["code"] == "OUTPUT_PART_ORDER" and not target.exists(), error
    # Exercise the real dynamic tool path with an oversized CSS opening and astral text.
    # Seven full sections, then a short tail and its last character fill the
    # document exactly. JSON escaping and UTF-16 units have different costs.
    parts = [html_opening()]
    parts.extend(f"<p>{i}{'玩法' * 16379}🌱</p>" for i in range(6))
    parts.extend(["\n</body></html".rjust(32767), ">"])
    assert [len(t.encode("utf-16-le")) // 2 for t in parts] == [32768]*7 + [32767,1]
    assert 131072 < len(json.dumps(parts[1])) < 262144
    for i, invalid in enumerate(({"part":1}, {"final":False}, {"part":0,"final":False},
                                 {"part":65,"final":True}, {"part":1,"final":"false"},
                                 {"part":1,"final":False,"content":"a"*32767 + "🌱"},
                                 {"part":1,"final":False,"content":"a\0b"})):
        error = tool_result(thread, turn, f"html-invalid-{i}", "create_file",
                            {"path":path, "content":"invalid", **invalid}, expect_error=True)
        assert json.loads(error)["code"] == "INVALID_ARGUMENT", error
    assert not target.exists()
    for number, text in enumerate(parts[1:], 2):
        final = number == len(parts)
        args = {"path":path, "content":text, "part":number, "final":final}
        if number in (8, 9):
            # Exhausting the document before final=true and going one unit
            # over on the final call must both leave the staged prefix intact.
            error = tool_result(thread, turn, f"html-limit-{number}", "create_file",
                                {**args,"content":text + "x"}, expect_error=True)
            assert json.loads(error)["code"] == "INVALID_ARGUMENT" and not target.exists(), error
        if number == 2:
            for i, bad in enumerate(({**args,"part":1}, {**args,"part":3}, {**args,"path":"@output/other.html"},
                                     {"path":path,"content":"premature"})):
                error = tool_result(thread, turn, f"html-conflict-{i}", "create_file", bad, expect_error=True)
                assert json.loads(error)["code"] == ("OUTPUT_PART_ORDER" if i < 2 else "OUTPUT_DRAFT_PENDING"), error
        assert not target.exists()
        saved = tool_result(thread, turn, "outputHtml" if final else f"html-stage-{number}", "create_file", args)
        assert saved["ok"] is True, saved
        if not final:
            assert saved["staged"] is True and (saved["part"], saved["next_part"]) == (number, number+1), saved
            assert "output_path" not in saved and not target.exists(), saved
    assert Path(saved["output_path"]) == target and target.read_bytes() == "".join(parts).encode("utf-8")
    tool_result(thread, turn, "html-overwrite", "create_file",
                {"path":path, "content":"replacement", "part":1, "final":True}, expect_error=True)


map_opening = ('<!doctype html><meta charset="utf-8"><title>模块关系图</title>'
               '<nav id="map"><a href="#quest">任务</a> → <a href="#reward">奖励</a></nav>')


def output_facts(thread):
    owner = host_state(output_budget.parent, "budget/sessions.json")["agents"]["b"]
    assert owner["thread"] == thread
    return owner["pinnedContext"]


def output_document(thread, turn, label):
    facts = output_facts(thread)
    target = Path(facts["output_directory"]) / facts["output_filename"]
    assert target.parent == root / "p/Output" and target.suffix.lower() == ".html" and not target.exists()
    # The host chooses the filename. Never predict a subject or a version number
    # from the prompt. Use a real earlier publication as the stale model path.
    previous = root / "published-map.json"
    revision = label != "outputMap"
    second = not revision and previous.exists()
    stale = "other.html"
    if second:
        saved = json.loads(previous.read_bytes())["items"][-2]
        receipt = json.loads(saved["contentItems"][0]["text"])
        old = Path(receipt["output_path"])
        assert receipt["ok"] and old.is_file() and old.parent == target.parent
        stale = old.name
    if revision:
        source = target.parent / facts["output_document_sources"][-1]
        assert source.parent == target.parent and source.is_file()
        prior_bytes = source.read_bytes()
        stale = source.name
        # Use the relay shipped with this host, including on a cold restart.
        spec = importlib.util.spec_from_file_location("document_guard", output_budget / "budget_guard.py")
        guard = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(guard)
        call = "topologyRecovered" if replay_topology else label
        if label == "outputLayout":
            call = "layout-" + layout_case
        opening = ('<!doctype html><meta charset="utf-8"><title>关系拓扑图</title>'
                   '<svg id="map"><path d="M25 20H125"/><a href="#quest"><text y="20">任务</text></a>'
                   '<a href="#reward"><text x="125" y="20">奖励</text></a></svg>')
        if replay_title:
            opening = map_opening.replace("模块关系图","模块总览")
        elif label == "outputLayout":
            opening = opening.replace("<svg", '<style>main{display:grid;grid-template-columns:1fr 1fr}'
                                      'section:not(:target){display:none}</style><main><svg')
        elif label == "outputRewrite":
            opening = '<!doctype html><meta charset="utf-8"><article><h1>修订稿</h1>'
    else:
        call = "outputMap2" if second else "outputMap"
        opening = map_opening
    path = "@output/" + target.name
    receipts = []

    def create(call_id, part, content):
        args = {"path":path, "part":part, "final":part == 2, "content":content}
        if revision:
            # The model repeats a stale filename, then omits path entirely.
            # Only the relay's actual response bytes may supply dynamic tool arguments.
            generated = {"part":part, "final":part == 2, "content":content}
            if part == 1:
                generated["path"] = "@output/" + stale
            item = {"type":"function_call", "call_id":call_id,
                    "name":"create_file", "arguments":json.dumps(generated), "status":"completed"}
            body = guard.encode({"status":"completed", "output":[item]})
            bound = guard.validate_governed(body, False, {("", "create_file")},
                                            False, {}, output_context=facts)
            published, = json.loads(bound)["output"]
            assert published["call_id"] == call_id and published["name"] == "create_file"
            normalized = json.loads(published["arguments"])
            assert normalized == args, normalized
            args = normalized
        result = tool(thread, turn, call_id, "create_file", args)
        assert result["success"], result
        # Forward actual native receipts to the host, including the publication on the resumed turn.
        item = native_item(call_id,"create_file",args,result["contentItems"][0]["text"])
        receipts.append(item)
        send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":item}})
        return json.loads(result["contentItems"][0]["text"])

    if not second or not (root / "map-staged").exists():
        staged = create("html-stage-" + call, 1, opening)
        assert staged["ok"] and staged["staged"] and staged["next_part"] == 2, staged
        assert "output_path" not in staged and not target.exists(), staged
        if second:
            mark("map-staged", staged["path"])
            assert stop[turn].wait(15), "Host did not interrupt the second map after staging"
            return
    else:
        assert not target.exists()
        error = tool_result(thread, turn, "map-repeated", "create_file",
                            {"path":path, "content":"duplicate", "part":1, "final":False}, expect_error=True)
        assert json.loads(error)["code"] == "OUTPUT_PART_ORDER", error
    # A model cannot rename the automatic target or reuse the previous map.
    error = tool_result(thread, turn, call + "-rename", "create_file",
                        {"path":"@output/" + stale, "content":"replacement", "part":1, "final":True}, expect_error=True)
    assert json.loads(error)["code"] == "INVALID_PATH", error
    details = ('<section id="quest">完成任务后发放奖励。</section>'
               f'<section id="reward">获得{2 if revision or second else 1}枚金币。</section><a href="#map">返回关系图</a>')
    if replay_title:
        details = details.replace("获得2枚金币","获得1枚金币")
    elif label == "outputLayout":
        details = '<aside>' + details + '</aside></main>'
    elif label == "outputRewrite":
        details = '<p>目标、阶段和验收条件</p></article>'
    saved = create(call, 2, details)
    assert saved["ok"] and Path(saved["output_path"]) == target, saved
    assert target.read_bytes() == (opening + details).encode("utf-8")
    if revision:
        assert source.read_bytes() == prior_bytes
    if (not revision and not second) or (replay_topology and not replay_title):
        # Rebuild subsequent cold-start histories with the actual receipts of both publications.
        prompt = "继续" if replay_topology else next(text for text, case in output_prompts.items() if case == "outputMap")
        items = [{"type":"userMessage","id":"user-" + turn,"content":[{"type":"text","text":prompt}]},
                 *receipts, {"type":"agentMessage","id":"answer-" + turn,"text":saved["output_path"]}]
        mark("published-topology.json" if replay_topology else "published-map.json",
             json.dumps({"id":turn,"status":"completed","items":items}))


def output_turn(thread, turn, label):
    # The mock app-server bypasses model instructions and talks directly to the real dynamic tool server.
    send({"id":"ready-" + turn, "method":"fixture/barrier", "params":{}})
    wait("ready-" + turn)
    if label == "outputReset":
        assert policies[thread]["type"] == "workspaceWrite", policies[thread]
        check_file_permissions(thread, turn, writable=True)
        error = tool_result(thread, turn, "ordinary-oversize", "create_file",
                            {"path":"Service/oversize.txt", "content":"a"*65536}, expect_error=True)
        assert "65536" in error and not (root / "p/Service/oversize.txt").exists(), error
        # The ordinary writable menu can use the same file transport. It must
        # neither inherit a document target nor extend the project write scope.
        path = "@output/交付记录"
        target = root / "p/Output/交付记录"
        invalid = (({"path":"Service/segmented.txt"}, "OUT_OF_SCOPE"),
                   ({"root":"Service"}, "INVALID_ARGUMENT"),
                   ({"path":"@output/../escape.txt"}, "INVALID_PATH"),
                   ({"part":2}, "OUTPUT_PART_ORDER"),
                   ({"content":"甲"*32767+"🌱"}, "INVALID_ARGUMENT"))
        for i, (change, code) in enumerate(invalid):
            args = {"path":path, "content":"denied", "part":1, "final":True, **change}
            error = tool_result(thread, turn, f"ordinary-invalid-{i}", "create_file", args, expect_error=True)
            assert json.loads(error)["code"] == code and not target.exists(), error
        assert not (root / "p/Service/segmented.txt").exists() and not (root / "p/escape.txt").exists()
        prefix = "阶段一\n" * 1500
        staged = tool_result(thread, turn, "ordinary-stage", "create_file",
                             {"path":path, "part":1, "final":False, "content":prefix})
        assert staged["ok"] and staged["staged"] and staged["path"] == path and staged["next_part"] == 2
        assert "output_path" not in staged and not target.exists()
        saved = tool_result(thread, turn, "ordinary-document", "create_file",
                            {"path":path, "part":2, "final":True, "content":"完成\n"})
        assert saved["ok"] and Path(saved["output_path"]) == target and target.read_bytes() == (prefix+"完成\n").encode()
        tool_result(thread, turn, "ordinary-after-export", "create_file",
                    {"path":"Service/ordinary.txt", "content":"ordinary project file\n"})
        return
    assert policies[thread]["type"] == "readOnly", policies[thread]
    listed = menu(thread)
    assert not {"edit_file", "delegate_tasks", "collaboration_request", "run_isolated_command", "run_project_command",
                "ticket_create_file", "ticket_apply_patch","update_plan"}.intersection(listed), list(listed)
    assert "create_file" in listed
    if label in required_parts:
        assert "export_command" not in listed, listed.keys()
    if label in bound_documents:
        return output_document(thread, turn, label)
    if label == "outputRestored":
        if os.getenv("AGENT_OUTPUT_SEED"):
            staged = tool_result(thread, turn, "html-stage-restored", "create_file",
                                 {"path":"@output/restored.html", "content":"<p>恢复", "part":1, "final":False})
            assert staged["staged"] is True and staged["next_part"] == 2 and "output_path" not in staged, staged
            mark("seed-staged", turn)
            assert stop[turn].wait(15), "Host did not interrupt after saving"
            return
        assert not (root / "p/Output/restored.html").exists()
        error = tool_result(thread, turn, "html-repeated", "create_file",
                            {"path":"@output/restored.html", "content":"<p>重复", "part":1, "final":False},
                            expect_error=True)
        assert json.loads(error)["code"] == "OUTPUT_PART_ORDER", error
        saved = tool_result(thread, turn, label, "create_file",
                            {"path":"@output/restored.html", "content":"策划案</p>", "part":2, "final":True})
        assert saved["ok"] and Path(saved["output_path"]) == root / "p/Output/restored.html", saved
        return
    if label == "outputUnfinished":
        # An upstream completed turn must not be mistaken for a published file.
        path = "@output/plan.html"
        invalid = tool_result(thread, turn, "html-missing-"+turn, "create_file",
                              {"path":path,"content":"invalid"}, expect_error=True)
        assert json.loads(invalid)["code"] == "INVALID_ARGUMENT", invalid
        first = not (root / "prior-draft").exists()
        staged = tool_result(thread, turn, "html-stage-unfinished-"+turn, "create_file",
                             {"path":path, "content":"discard this draft" if first else html_opening(),
                              "part":1, "final":False})
        mark("prior-draft")
        assert staged["ok"] is True and staged["staged"] is True and staged["next_part"] == 2, staged
        assert "output_path" not in staged and not (root / "p/Output/plan.html").exists()
        return
    if label == "outputHtml":
        return output_html(thread, turn)
    if label == "outputDefault":
        error = tool_result(thread, turn, "ordinary-part-too-long", "create_file",
                            {"path":"@output/摘要.md", "part":1, "final":True, "content":"甲"*32767+"🌱"},
                            expect_error=True)
        assert json.loads(error)["code"] == "INVALID_ARGUMENT", error
        exact = "甲"*32766+"🌱"
        saved = tool_result(thread, turn, "optional-part-limit", "create_file",
                            {"path":"@output/边界.txt", "part":1, "final":True, "content":exact})
        assert saved["ok"] and Path(saved["output_path"]).read_bytes() == exact.encode(), saved
    command = listed["export_command"]
    assert command["type"] == "function"
    directory, name, content = {
        "outputCommand": ("Output", "清单.txt", "proof.txt\n"),
        "outputExplicit": ("Common", "报告.md", "# 报告\n"),
        "outputDefault": ("Output", "摘要.md", "# 摘要\n"),
    }[label]
    # Reject both an otherwise writable source path and destinations outside the bound directory.
    for i, path in enumerate(("Service/" + name, "@output/../Service/" + name, (root / "q" / name).as_posix())):
        tool_result(thread, turn, f"{label}-escape-{i}", "create_file",
                    {"path":path, "content":"unexpected"}, expect_error=True)
    if label != "outputDefault":
        tool_result(thread, turn, label + "-rename", "create_file",
                    {"path":"@output/unrequested.md", "content":"unexpected"}, expect_error=True)
    if label == "outputCommand":
        # No extra fields, scope changes or invalid input lists may reach the export runner.
        invalid = [{"root":"Service"}, {"extra":True}, {"public_note":"unexpected"},
                   {"inputs":[], "extra":True}, {"inputs":[], "root":"Service"}]
        invalid.extend({"inputs":value} for value in (
            None, "proof.txt", [1], ["../proof.txt"], ["@output/old.txt"], [".", "proof.txt"],
            [f"file-{i}" for i in range(65)]))
        for i, extra in enumerate(invalid):
            error = tool_result(thread, turn, f"output-bad-command-{i}", "export_command",
                                {"path":name, "command":"printf unexpected", **extra}, expect_error=True)
            assert json.loads(error)["code"] == "INVALID_ARGUMENT", error
    saved = tool_result(thread, turn, label, "create_file", {"path":"@output/" + name, "content":content})
    assert saved["ok"] and Path(saved["output_path"]) == root / "p" / directory / name, saved


def assignment(thread, turn, name, kind="read"):
    task = {"kind":kind, "title":name, "goal":name, "scope":".", "input":"Read proof.txt", "acceptance":"Read the fixture"}
    result = tool(thread, turn, name, "delegate_tasks", {"tasks":[task]})
    mark("returned-" + name, json.dumps(result))


def parent_read(thread, turn):
    wait("started-during")
    result = tool(thread, turn, "parent-proof", "read_file", {"path":"proof.txt"}, "sent-parent-proof")
    mark("returned-parent-proof", json.dumps(result))


def classify(prompt):
    if os.getenv("AGENT_TRACE_PROTOCOL"):
        if prompt.startswith("第一轮"):
            return "first"
        if prompt.startswith("第二轮"):
            return "pair"
        for name in ("left", "right"):
            if "任务：" + name in prompt:
                return name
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
        assert thread in dynamic and "ticket_build" in dynamic[thread]
        # The read barrier also proves that the forged approval notification was consumed.
        args = {"path":"proof.txt"}
        assert tool(thread, turn, "child-read", "read_file", args)["success"]
        assert not tool(thread, turn, "child-read", "read_file", args)["success"]
        mark("review-child-read")
        wait("allow-nativeChild")
        stop[turn].set()
        send({"method":"thread/closed","params":{"threadId":thread}})
        assert not tool(thread, turn, "late-read", "read_file", args)["success"]
        mark("review-closed")
        return
    review(thread, turn, "shared-review", "inProgress")
    if label == "nativeGate":
        listed = menu(thread)
        assert {"delegate_tasks","read_file"} <= listed.keys()
        review(thread, turn, "second-review", "inProgress")
        command = {"threadId": thread, "turnId": turn, "itemId": "human", "command": "fixture"}
        command["approvalId"] = "same-native-decision"
        send({"id": "fixture-resolved-approval", "method": "item/commandExecution/requestApproval",
              "params": command})
        send({"id": "fixture-first-approval", "method": "item/commandExecution/requestApproval",
              "params": command})
        send(dict(method="serverRequest/resolved",params=dict(threadId=thread,requestId="fixture-resolved-approval")))
        send(dict(id="approval-ready",method="fixture/barrier",params={}))
        wait("human-accepted")
        send({"id": "fixture-human-approval", "method": "item/commandExecution/requestApproval",
              "params": dict(command, approvalId="native-retry-1")})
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


def native_order(thread, turn, mode, direct=False):
    path = "Service/parcel.go"
    def run(key, name, args, blocked=False):
        return tool_result(thread, turn, key, name, args, expect_error=blocked)
    def step(action, **fields):
        return run(action, "ticket_workflow", dict(action=action, **fields))
    if not direct:
        ticket = run("assignment", "collaboration_inbox", {"number":1})
        assert ticket["workflow_state"]["mode"] == mode
    read = run("read-source", "ticket_read_file", {"path":path})
    patch = dict(path=path, expected_version=read["version"], start_line=3, end_line=3,
                 new_text="func Capacity() int { return 7 }")
    run("no-early-edit","ticket_apply_patch",patch,True)
    run("no-fake-proof","ticket_workflow",{"action":"verify","id":"A","callId":"invented","evidence":"passed"},True)
    build = {"system":"go","cwd":"Service","mode":"test"}
    if mode == "debug":
        red = json.loads(run("reproduce","ticket_build",build,True))
        assert red["exit_code"] != 0 and "unknownCapacity" in red["output"], red
        run("no-fix-before-analysis","ticket_apply_patch",patch,True)
        assert step("compare",reference="TestCapacity",difference="missing symbol")["stage"] == "hypothesize"
        assert step("hypothesize",cause="undefined constant",experiment="return the expected value")["stage"] == "fix"
    else:
        item = dict(id="A",requirement="Capacity must be seven",task="fix return value",check="test")
        assert step("propose",proposal="repair package",design="use constant",items=[item])["stage"] == "apply"
        run("no-edit-before-apply","ticket_apply_patch",patch,True)
        assert step("apply")["stage"] == "implement"
    run("edit","ticket_apply_patch",patch)
    delivery = dict(action="deliver",note="TestCapacity passed",path_base="project",paths=[path])
    if not direct:
        run("missing-proof","collaboration_request",delivery,True)
    if mode == "spec":
        step("task",id="A",result="restored constant")
        run("compile","ticket_build",dict(system="go",cwd="Service"))
        run("compile-only","ticket_workflow",dict(action="verify",id="A",callId="compile",evidence="ok"),True)
    green = run("retest","ticket_build",build)
    assert green["exit_code"] == 0 and green["reused"] is False, green
    if mode == "spec":
        assert step("verify",id="A",callId="retest",evidence="TestCapacity passed")["stage"] == "ready"
    if not direct:
        assert run("deliver","collaboration_request",delivery)["status"] == "delivered"


def isolated_order(thread, turn):
    if mode := os.getenv("AGENT_NATIVE_WORKFLOW"):
        return native_order(thread, turn, mode)
    store = filesystem_path(root / "profile") / "workspaces"
    assert list(store.glob("*/tickets/1/identity.json")), "Worker started before workspace preflight"
    registered = menu(thread)
    assert set(registered) == {"collaboration_inbox", "collaboration_request", "run_isolated_command", "ticket_build", "ticket_workflow",
                      "ticket_list_directory", "ticket_find_files", "ticket_read_file", "ticket_search_text",
                      "ticket_create_file", "ticket_apply_patch", "ticket_get_changes", "ticket_checkpoint",
                      "ticket_read_draft", "ticket_stage_text", "rea_inspect"}, set(registered)
    description = registered["ticket_checkpoint"]["description"].lower()
    assert all(part in description for part in ("current menu", "on its own", "voluntarily", "binds the next")), description
    for name in ("delegate_tasks", "read_file", "create_file", "edit_file", "run_project_command", "exec_command", "apply_patch"):
        assert not tool(thread, turn, "denied-"+name, name, {})["success"], name
    order = tool_result(thread, turn, "read-order", "collaboration_inbox", {"number":1})
    assert (order["number"], order["revision"], order["status"], order["responder"]) == (1, 2, "accepted", "a"), order
    assert (order["execution_kind"], order["execution_phase"]) == ("execute", "running"), order
    if os.getenv("AGENT_PROTOCOL_CASE") == "rea-dispatch":
        from ReaInspection import exercise
        exercise(root, thread, turn, registered.values(), tool_result)
    inbox = tool_result(thread, turn, "list-orders", "collaboration_inbox", {})
    row = next(r for r in inbox["requests"] if r["number"] == 1)
    assert (row["execution_kind"], row["execution_phase"]) == ("execute", "running"), row
    # A provider may emit a whole read batch despite supports_parallel_tool_calls=false.
    # First send three file reads and five directory listings. Then introduce a
    # genuine failure and verify that all the other callers still get their own reply.
    for attempt, middle in enumerate(("Service/go.mod", "Service/missing.txt")):
        batch = [("ticket_read_file", path) for path in ("Service/proof.txt", middle, "proof.txt")]
        batch += [("ticket_list_directory", path) for path in (".", "Common", "Service", "Service/extension", "Service/loader")]
        barrier = threading.Barrier(len(batch))
        def burst(item):
            i, (name, path) = item
            barrier.wait(10)
            return tool(thread, turn, f"burst-{attempt}-{i}", name, {"path": path})
        with ThreadPoolExecutor(max_workers=len(batch)) as pool:
            results = list(pool.map(burst, enumerate(batch)))
        for (name, path), response in zip(batch, results):
            text = response["contentItems"][0]["text"]
            assert response["success"] != (path == "Service/missing.txt"), (path, text[:150])
            receipt = json.loads(text)
            assert receipt["path"] == path, (path, receipt)
            if not response["success"]:
                assert receipt["code"] == "NOT_FOUND", receipt
            else:
                assert ("lines" if name == "ticket_read_file" else "entries") in receipt, receipt
    # Replay both observed build requests, including their original nested env
    # values. Reject the extra field before setting up any build process.
    cache = {"GOCACHE":"/tmp/build-r1v5/go-build","GOTMPDIR":"/tmp/build-r1v5/tmp"}
    def invalid_build(key, arguments):
        result = tool(thread, turn, key, "ticket_build", arguments)
        assert not result["success"], result
        error = json.loads(result["contentItems"][0]["text"])
        assert error["ok"] is False and error["code"] == "INVALID_ARGUMENT", error
        return error["message"]
    for key, env in (("with-flags", {**cache,"GOFLAGS":"-trimpath"}), ("without-flags", cache)):
        reason = invalid_build(key, {"system":"go","cwd":"GFoundation","env":env})
        assert "未注册字段 env" in reason and "允许字段：cwd, fresh, mode, system" in reason and "缺少" not in reason, reason
    assert "字段 fresh 必须为 boolean" in invalid_build("wrong-fresh", {"system":"go","cwd":"Service","fresh":"true"})
    assert "缺少必填字段 cwd" in invalid_build("missing-cwd", {"system":"go"})
    assert "字段 system 只接受 go, cmake" in invalid_build("bad-system", {"system":"cargo","cwd":"Service"})
    assert "字段 cwd 必须为 string" in invalid_build("wrong-type", {"system":"go","cwd":False})
    direct_path = "Service/assigned.txt"
    direct = tool(thread, turn, "create-assigned-file", "ticket_create_file",
                  {"path":direct_path, "content":"written in the project"})
    assert direct["success"] and (root / "p" / direct_path).read_bytes() == b"written in the project", direct
    from CheckTicketChunks import check_chunks
    check_chunks(tool, thread, turn)
    outside = tool(thread, turn, "deny-unassigned-file", "ticket_create_file",
                   {"path":"outside.txt", "content":"outside the assignment"})
    assert not outside["success"] and not (root / "p/outside.txt").exists(), outside
    paths = []
    if os.getenv("AGENT_VERIFY_ISOLATED_EXEC") == "1":
        def file_tool(call, name, arguments, success=True):
            response = tool(thread, turn, call, name, arguments)
            assert response["success"] == success, (call, response)
            return json.loads(response["contentItems"][0]["text"])

        target = "Service/parcel.go"
        checkpoint = file_tool("select-change", "ticket_checkpoint", {"next":"change","reason":"Fix the unresolved capacity symbol."})
        assert checkpoint["ok"] and checkpoint["next"] == "change", checkpoint
        file_tool("invalid-choice", "ticket_checkpoint", {"next":"invent","reason":"unknown capability"}, False)
        found = file_tool("find-source", "ticket_find_files", {"pattern": "parcel.go"})
        assert target in json.dumps(found), found
        read = file_tool("read-source", "ticket_read_file", {"path": target})
        assert "unknownCapacity" in json.dumps(read), read
        build_args = {"system":"go", "cwd":"Service"}
        red = file_tool("build-original", "ticket_build", build_args, False)
        assert red["exit_code"] != 0 and "unknownCapacity" in red["output"], red
        assert red["reused"] is False
        line, = [line for line in read["lines"] if "return unknownCapacity" in line["text"]]
        edit = {"path":target, "expected_version":read["version"], "start_line":line["number"], "end_line":line["number"],
                "new_text":line["text"].replace("return unknownCapacity", "return 7")}
        changed = file_tool("fix-source", "ticket_apply_patch", edit)
        assert changed["version"] != read["version"], changed
        new_path = "Service/created.go"
        new_args = {"path":new_path, "content":read["lines"][0]["text"] + "\n" + "// created\n" * 900}
        created = file_tool("create-new", "ticket_create_file", new_args)
        assert created["status"] == "added" and created["base_version"] == "absent"
        duplicate = file_tool("reject-duplicate", "ticket_create_file", {**new_args, "content":"overwritten"}, False)
        assert duplicate["code"] == "ALREADY_EXISTS"
        assert file_tool("read-created", "ticket_read_file", {"path":new_path})["version"] == created["version"]
        assert (root / "p" / new_path).read_bytes() == new_args["content"].encode()
        patched = (root / "p" / target).read_bytes()
        assert b"return 7" in patched and b"unknownCapacity" not in patched
        stale = file_tool("reject-stale-source", "ticket_apply_patch", edit, False)
        assert stale["code"] == "VERSION_CHANGED" and (root / "p" / target).read_bytes() == patched, stale
        changes = file_tool("changes", "ticket_get_changes", {})
        assert target in json.dumps(changes), changes
        green = file_tool("build-edited", "ticket_build", build_args)
        assert green["ok"] and green["exit_code"] == 0 and green["candidate_version"] != red["candidate_version"], green
        assert green["reused"] is False and green["original_call_id"] == "build-edited"
        def repeat_build(call, args):
            result = file_tool(call, "ticket_build", args, False)
            assert result["ok"] is False and result["code"] == "DUPLICATE_ACTION" and "started" not in result,result
            assert all(k not in result for k in ("input_files","artifact_dir","artifact_path","reused")), result
            return result
        assert "input_files" not in green
        repeated = repeat_build("build-unchanged", build_args)
        repeat_build("build-defaults", dict(build_args,mode="default",fresh=False))
        assert b"return 7" in (root / "p" / target).read_bytes()
        mark("verified-structured-build", json.dumps({"before":red, "after":green, "repeated":repeated, "path":target}))
        plugin_args = {"system":"go", "cwd":"Service/extension", "mode":"plugin"}
        bad_mode = tool(thread, turn, "reject-cmake-mode", "ticket_build", {**plugin_args, "system":"cmake"})
        assert not bad_mode["success"] and "仅 Go 接受 mode" in bad_mode["contentItems"][0]["text"], bad_mode
        plugin = file_tool("build-plugin", "ticket_build", {**plugin_args, "fresh":True})
        artifact = plugin["artifact_path"]
        assert plugin["mode"] == "plugin" and not plugin["reused"]
        assert artifact == plugin["artifact_dir"] + "/plugin.so" and artifact.startswith("/tmp/build-")
        saved = repeat_build("repeat-plugin", dict(plugin_args, fresh=True))
        ordinary = file_tool("default-after-plugin", "ticket_build", {"system":"go", "cwd":"Service/extension"}, False)
        assert not ordinary["reused"] and ordinary["mode"] == "default" and "main" in ordinary["output"], ordinary
        loaded = tool(thread, turn, "load-go-plugin", "run_isolated_command",
                      {"cwd":"Service", "command":"go run -mod=readonly ./loader " + shlex.quote(artifact)})
        loader = loaded["contentItems"][0]["text"]
        assert loaded["success"] and "PLUGIN_CAPACITY=21" in loader, loaded
        temporary = tool(thread, turn, "shell-temp-only", "run_isolated_command",
                         {"cwd":"Service", "command":"touch /tmp/receipt-probe; echo '{\"workspaceChanged\":true}'; exit 7"})
        assert not temporary["success"] and temporary["contentItems"][0]["text"].startswith("exit_code=7\n"), temporary
        assert not file_tool("no-project-shared-libs", "ticket_find_files", {"pattern":"*.so"})["matches"]
        mark("verified-go-plugin", json.dumps({"plugin":plugin, "repeated":saved, "ordinary":ordinary, "loader":loader}))
        host_marker = (root / "p/Service/proof.txt").resolve()
        guest_host_path = str(host_marker)
        if os.name == "nt":
            guest_host_path = "/mnt/" + host_marker.drive[0].lower() + host_marker.as_posix()[2:]
        probe = """import errno, pathlib, sys
P = pathlib.Path
assert P('/workspace/Service/proof.txt').read_text() == 'proof from fixture p'
assert 'return 7' in P('/workspace/Service/parcel.go').read_text()
assert not P('/tmp/receipt-probe').exists()
for path in [P('/workspace/proof.txt'), P(sys.argv[1]), P(sys.argv[1]).with_name('parcel.go')]:
    try:
        with path.open('a') as f: f.write('fixture-write')
    except OSError as e:
        assert e.errno in (errno.ENOENT, errno.EPERM, errno.EACCES, errno.EROFS), e
    else:
        raise RuntimeError(f'external marker was writable: {path}')
P('/tmp/ticket-marker').write_text('private temporary value')
P('/workspace/Service/proof.txt').write_text('private changes')
P('/workspace/Service/isolated-receipt.txt').write_text('temporary build output')
print('{"workspaceChanged":false}')
print('ISOLATED_WRITE_PROBE_OK')
"""
        command = "python3 -I -c " + shlex.quote(probe) + " " + shlex.quote(guest_host_path)
        checked = tool(thread,turn,"check-writes","run_isolated_command",{"command":command,"cwd":"."})
        assert checked["success"] and "ISOLATED_WRITE_PROBE_OK" in checked["contentItems"][0]["text"], checked
        duplicate = file_tool("check-writes-again","run_isolated_command",{"cwd":".","command":command},False)
        assert duplicate["code"] == "DUPLICATE_ACTION", duplicate
        assert host_marker.read_text() == "proof from fixture p"
        assert (root / "p" / target).read_bytes() == patched
        assert not (host_marker.parent / "isolated-receipt.txt").exists()
        paths = ["Service/isolated-receipt.txt"]
        file_tool("create-delivery", "ticket_create_file", {"path":paths[0], "content":"candidate from ticket one"})
        assert (root / "p" / paths[0]).read_text() == "candidate from ticket one"
        refused = tool(thread, turn, "unbuilt-attachment", "collaboration_request",
                       {"action":"deliver", "number":order["number"], "revision":order["revision"],
                        "note":"Created after build", "path_base":"project", "paths":paths})
        assert not refused["success"] and paths[0] in refused["contentItems"][0]["text"], refused
        built = file_tool("build-delivery", "ticket_build", build_args)
        assert built["ok"] and built["candidate_version"] != green["candidate_version"], built
        mark("verified-isolated-writes")
    proof = tool_result(thread, turn, "read-report-source", "ticket_read_file", {"path":"Service/proof.txt"})
    line, = proof["lines"]
    assert proof["ok"] and (line["number"], line["text"]) == (1,"proof from fixture p"), proof
    reason = "The assigned proof file has been read. Report its first line to the requester."
    checkpoint = tool_result(thread, turn, "report-decision", "ticket_checkpoint", {"next":"report","reason":reason})
    assert checkpoint["ok"] is True and checkpoint["next"] == "report" and checkpoint["reason"] == reason, checkpoint

    profile = filesystem_path(root / "profile")
    jobs = host_state(profile, "collaboration-dispatch.json")["jobs"]
    job, = [row for row in jobs if row["number"] == order["number"]]
    assert (job["kind"], job["owner"], job["phase"], job["turn"], job["revision"]) == ("execute", "a", "running", turn, 2), job
    note = "Service/proof.txt:1 reads " + line["text"]
    delivery = {"action":"deliver","number":order["number"],"revision":order["revision"],"note":note}
    if paths:
        delivery.update(path_base="project", paths=paths)
    receipt = tool_result(thread, turn, "deliver", "collaboration_request", delivery)
    assert (receipt["number"], receipt["status"], receipt["revision"], receipt["delivery_version"],
            receipt["requester"], receipt["responder"]) == (1, "delivered", 3, 1, order["requester"], "a"), receipt
    mark("voluntary-report.json", json.dumps({"thread":thread, "turn":turn, "running":job, "checkpoint":checkpoint,
                                               "delivery":receipt, "note":note}))


def check_external_creation(thread, turn, project, *, create_only):
    projects = host_state(root / "profile", "projects.json")["projects"]
    configured, = [Path(row["outputDirectory"]) for row in projects if row["id"] == project]
    listed = menu(thread, turn)
    assert "create_file" in listed and ("export_command" in listed) == (not create_only), listed.keys()
    path = "@output/external.md"
    text = "# 外部报告\n"
    published = tool_result(thread, turn, "external-report", "create_file", {"path":path, "content":text})
    assert published["ok"] and published["path"] == path and Path(published["output_path"]) == configured / "external.md", published
    assert published["version"] == hashlib.sha256(text.encode()).hexdigest(), published
    for index, args in enumerate((
            {"path":path}, {"path":"@output/../restricted.md"}, {"path":"@OUTPUT/restricted.md"},
            {"path":"./@output/restricted.md"}, {"path":"@output/restricted.md", "root":"."},
            {"path":(configured / "restricted.md").as_posix()})):
        tool_result(thread, turn, f"deny-output-{index}", "create_file", {**args, "content":"denied"}, expect_error=True)
    tool_result(thread, turn, "deny-output-read", "read_file", {"path":path}, expect_error=True)
    tool_result(thread, turn, "deny-output-edit", "edit_file",
                {"path":path, "expected_version":published["version"], "old_text":text, "new_text":"denied"}, expect_error=True)
    if create_only:
        tool_result(thread, turn, "deny-output-command", "export_command",
                    {"path":"restricted.md", "command":"printf denied", "inputs":[]}, expect_error=True)
    assert (configured / "external.md").read_bytes() == text.encode()
    assert not (configured / "restricted.md").exists() and not (configured.parent / "restricted.md").exists()


def check_coordinator_publication(thread, turn, publish):
    registry = host_state(root / "profile", "budget/sessions.json")
    owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
    facts = owner["pinnedContext"]
    assert owner["role"] == "project_lead" and len(registry["projectSessions"]["p"]) > 1
    assert facts["output_only"] is publish and facts["output_writable"] is publish
    assert facts.get("output_create_only", False) is publish and not facts["verificationOnly"]
    assert not facts["native_commands"] and not facts["project_commands"] and not facts.get("isolated_work_order")
    assert facts["sandbox"] == "read-only" and facts["approval_policy"] == "never"
    assert set(menu(thread, turn)) == {"collaboration_request", "collaboration_inbox"} | ({"create_file"} if publish else set())
    path = "@output/brief.md"
    target = root / "lead reports/brief.md"
    assert not target.exists()
    if not publish:
        tool_result(thread, turn, "no-export", "create_file", dict(path=path, content="denied"), expect_error=True)
        assert not target.exists()
        return
    assert facts["output_filename"] == target.name and facts["output_parts"]
    assert Path(facts["output_directory"]) == target.parent
    for index, bad in enumerate((dict(path="brief.md"), dict(path=path, root="."),
                                 dict(path="@output/other.md"), dict(path="@output/../brief.md"),
                                 dict(path=target.as_posix()))):
        tool_result(thread, turn, f"bad-file-{index}", "create_file",
                    dict(**bad, part=1, final=True, content="denied"), expect_error=True)
    for name, args in (("edit_file", dict(path="proof.txt", old_text="proof", new_text="denied")),
                       ("export_command", dict(path="brief.md", command="printf denied", inputs=[])),
                       ("ticket_create_file", dict(path=path, content="denied")),
                       ("collaboration_request", dict(action="sign", number=1, revision=3, note="denied"))):
        tool_result(thread, turn, "forbidden-" + name, name, args, expect_error=True)
    first = tool_result(thread, turn, "brief-section", "create_file",
                        dict(path=path, part=1, final=False, content="# 摘要\n"))
    assert first["staged"] and first["next_part"] == 2 and not target.exists(), first
    result = tool_result(thread, turn, "brief-final", "create_file",
                         dict(path=path, part=2, final=True, content="已核对。\n"))
    assert result["ok"] and result["path"] == path and Path(result["output_path"]) == target
    assert result["version"] == hashlib.sha256(target.read_bytes()).hexdigest()
    assert not (target.parent / "other.md").exists() and not (root / "brief.md").exists()


def check_directories(thread, turn):
    registry = host_state(root / "profile", "budget/sessions.json")
    owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
    context = owner["pinnedContext"]
    roots = context["workspace_roots"]
    assert context["relative_directories"] == ["."]
    assert context.get("workspace_labels", ["."]) == [".", *roots[1:]]
    if len(roots) == 3:
        assert owner["role"] == "project_lead" and context["output_create_only"]
        assert context["output_directory"] not in roots
        check_external_creation(thread, turn, "p", create_only=True)
    primary = tool(thread, turn, turn + "-default", "read_file", {"path":"proof.txt"})
    assert primary["success"] and "proof.txt:1: proof from fixture p" in primary["contentItems"][0]["text"], primary
    for path, expected in ((root / "extra", "first"), (Path(os.environ["AGENT_SECOND_ROOT"]), "second")):
        label = path.as_posix()
        args = {"root":label, "path":"proof.txt"}
        allowed = label in roots[1:]
        result = tool(thread, turn, turn + "-" + expected, "read_file", args)
        assert result["success"] == allowed, result
        if allowed:
            assert "proof.txt:1: " + expected in result["contentItems"][0]["text"], result
        if expected == "second" and len(roots) == 2:
            tool_result(thread, turn, turn + "-write", "create_file",
                        {"root":label, "path":"新增 文件.txt", "content":"from lead"})


def resumed_dispatch(thread, turn):
    try:
        wait("owner-ready-" + spec_phase)
        args = dict(action="create", peer="a", title="Inspect the public version", acceptance="Report the result")
        if spec_phase == "missing":
            assert not tool(thread, turn, "first-dispatch", "collaboration_request", args)["success"]
        else:
            assert "collaboration_request" in menu(thread)
            reply = tool_result(thread, turn, "first-dispatch", "collaboration_request", args)
            assert reply["number"] == 1 and reply["responder"] == "a", reply
        mark("resumed-" + spec_phase)
    except Exception as exc:
        mark("protocol-failure", f"resumed {spec_phase}: {exc!r}")


def dispatch_specification(thread, turn, label):
    if label.startswith("spec-holder-"):
        wait("allow-" + label)
        return
    kind, index = label.rsplit("-", 1)
    number = int(index) + 1
    if kind == "spec-request":
        send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":{
            "type":"userMessage","id":"user-"+turn,"content":[{"type":"text","text":label}]}}})
    send({"id":"ready-" + turn,"method":"fixture/barrier","params":{}})
    wait("ready-" + turn)
    if kind == "spec-request":
        args = dict(action="create", peer="a", title="Inspect the proof", acceptance="Report the first line")
        created = tool_result(thread, turn, "create-"+index, "collaboration_request", args)
        assert created["number"] == number, created
    elif kind == "execute":
        order = tool_result(thread, turn, "order-"+index, "collaboration_inbox", {"number":number})
        assert order["status"] == "accepted" and order["revision"] == 2, order
        read = tool_result(thread, turn, "read-"+index, "ticket_read_file", {"path":"Service/proof.txt"})
        line, = read["lines"]
        assert "proof from fixture p" in line["text"], line
        args = dict(action="deliver", number=number, revision=2, note=line["text"])
        delivered = tool_result(thread, turn, "deliver-"+index, "collaboration_request", args)
        assert delivered["status"] == "delivered", delivered
    else:
        assert kind == "review", kind
        report = tool_result(thread, turn, "report-"+index, "collaboration_inbox",
                             {"number":number,"delivery_version":1})
        assert "proof from fixture p" in report["note"], report
        args = dict(action="sign", number=number, revision=3, note="Checked the first line")
        signed = tool_result(thread, turn, "sign-"+index, "collaboration_request", args)
        assert signed["status"] == "signed", signed
        mark("signed-spec-"+index)


def execute(thread, turn, label):
    try:
        mark("started-" + label)
        if mapped_phase:
            from CheckMappedRoot import exercise
            send({"id":"ready-" + turn,"method":"fixture/barrier","params":{}})
            wait("ready-" + turn)
            exercise(root, thread, turn, label, tool, trace_prompts[turn]["items"])
        elif mixed_question:
            send(dict(id="ready-"+turn,method="fixture/barrier",params={}))
            wait("ready-"+turn)
            from ReadOnlyContinuation import check_intent
            check_intent(root,thread,turn,label,menu(thread,turn),tool_result,tool)
            mark("checked-intent-"+label)
        elif read_only:
            send(dict(id="ready-"+turn,method="fixture/barrier",params={}))
            wait("ready-"+turn)
            from ReadOnlyContinuation import exercise
            exercise(root,thread,trace_prompts.pop(turn),menu(thread,turn),policies[thread],tool_result,send)
            return
        elif missing_fact:
            if os.getenv("AGENT_ACCEPTANCE_PHASE","").startswith("handoff"):
                assert os.getenv("AGENT_ACCEPTANCE_PHASE")=="handoff"
                send(dict(id="ready-"+turn,method="fixture/barrier",params={}))
                wait("ready-"+turn)
                selected = menu(thread,turn)
                assert not {"ticket_apply_patch","ticket_create_file","edit_file","run_project_command"}.intersection(selected)
                if label=="handoff-check":
                    assert "collaboration_inbox" in selected and not {
                        "ticket_stage_text", "create_file", "apply_patch", "ticket_run_command"
                    }.intersection(selected), sorted(selected)
                    first, check = map(json.loads,(root/"handoff-events.jsonl").read_bytes().splitlines())
                    assert first["thread"]==thread and first["turn"]!=turn and check["turn"]==turn
                    before, after = first["event"], check["event"]
                    assert "reconcile" not in before and after["reconcile"] is True
                    for key in ("kind","number","revision","requester","responder","project"):
                        assert before[key]==after[key], (before,after)
                    row=tool_result(thread,turn,"handoff-inbox","collaboration_inbox",dict(number=before["number"]))
                    assert row["status"]=="accepted" and row["revision"]==before["revision"],row
                    mark("verified-handoff-check", turn)
                elif label=="order":
                    assert "ticket_build" in selected and "ticket_read_file" in selected
                    reply=tool_result(thread,turn,"new-auth-read","ticket_read_file",dict(path="Service/proof.txt"))
                    assert reply["lines"][0]["text"]=="proof from fixture p",reply
                    mark("verified-handoff-worker",thread)
                else:
                    assert "collaboration_request" in selected and "ticket_build" not in selected, (sorted(selected),thread,turn)
                    child, = [s for s in host_state(output_budget.parent,"sessions.json")["sessions"]
                              if s["projectId"]=="p" and s.get("parentSessionId")]
                    args=dict(action="create",peer=child["id"],title="Run existing tests without editing files",
                              acceptance="Report test results")
                    result=tool_result(thread,turn,"handoff-create","collaboration_request",args)
                    assert result["responder"]==child["id"] and result["existing_ticket"] is False,result
                    assert "reuse_reason" not in result,result
                    retry=tool_result(thread,turn,"handoff-idempotent","collaboration_request",args)
                    assert retry["number"]==result["number"] and retry["existing_ticket"] is True,retry
                    assert retry["reuse_reason"]=="idempotent" and retry["responder"]==child["id"],retry
                    mark("handoff-receipts.json",json.dumps([result,retry]))
                    mark("verified-handoff-lead",turn)
            elif missing_fact == "edits":
                proof = tool_result(thread,turn,"proof-no-edit","ticket_build",dict(
                    system="go",cwd="Service/extension",mode="plugin"))
                assert proof["exit_code"] == 0 and not proof["reused"], proof
        elif requirement_dispatch:
            dispatch_specification(thread, turn, label)
        elif verification_direct or (verification_ticket and label == "order"):
            from VerificationOnly import exercise
            send(dict(method="turn/plan/updated",params=dict(threadId=thread,turnId=turn,
                      plan=[dict(step="restricted-plan",status="pending")])))
            send({"id":"ready-" + turn,"method":"fixture/barrier","params":{}})
            wait("ready-" + turn)
            if verification_ticket:
                row = tool_result(thread, turn, "assignment", "collaboration_inbox", {"number":1})
                assert row["workflow_state"]["verificationOnly"] is True, row
            exercise(root, thread, turn, menu(thread, turn), tool,
                     build=bool(os.getenv("AGENT_VERIFY_GO") and label != "verify"))
            if verification_ticket:
                delivery = dict(action="deliver", note="TestReadOnlySource passed")
                assert tool_result(thread, turn, "verified", "collaboration_request", delivery)["status"] == "delivered"
            elif label == "verify":
                item = {"type":"userMessage","id":"first-input","content":[{"type":"text","text":verification_request}]}
                paused = {"id":turn,"status":"interrupted","items":[item]}
                (root / (thread + ".json")).write_text(json.dumps([paused]),encoding="utf-8")
                send({"method":"turn/completed","params":{"threadId":thread,"turn":paused}})
                return
        elif label in output_prompts.values():
            output_turn(thread, turn, label)
            if os.getenv("AGENT_OUTPUT_SEED"):
                return
        elif os.getenv("AGENT_DIRECT_WORKFLOW"):
            send({"id":"ready-" + turn,"method":"fixture/barrier","params":{}})
            wait("ready-" + turn)
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "resume":
                def direct_binding():
                    registry = host_state(root / "profile", "budget/sessions.json")
                    owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
                    return owner["pinnedContext"].get("session_work")
                binding = direct_binding()
                mark("resume-direct-turn")
                wait("ready-direct-resume")
                assert binding and direct_binding() == binding, "Lost active task binding after resume"
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "coordinator-output":
                check_coordinator_publication(thread, turn, label == "leadExport")
            elif os.getenv("AGENT_DIRECT_WORKFLOW") == "additional-directories":
                check_directories(thread, turn)
            elif os.getenv("AGENT_DIRECT_WORKFLOW") == "managed-command":
                from ManagedCommand import exercise
                exercise(root, thread, turn, label, menu(thread), tool)
                if label == "managedExport":
                    for case, inputs, command in (
                        ("empty", [], "test ! -e proof.txt && printf empty"),
                        ("selected", ["Service/proof.txt"], "test ! -e proof.txt && cat Service/proof.txt"),
                        ("full", ["."], "cat proof.txt"),
                    ):
                        name = case + ".txt"
                        result = tool_result(thread, turn, "export-" + case, "export_command",
                                             {"path":name, "inputs":inputs, "command":command})
                        path = root / "p/Output" / name
                        assert result["ok"] and Path(result["output_path"]) == path
                        assert path.read_bytes() == (b"empty" if case == "empty" else b"proof from fixture p")
            elif label in ("topicB","topicBContinue"):
                available = menu(thread,turn)
                assert "read_file" in available and "ticket_read_file" not in available, sorted(available)
                tool_result(thread,turn,"not-a-"+turn,"ticket_read_file",dict(path="Service/parcel.go"),expect_error=True)
            elif label == "directChat":
                check_file_permissions(thread, turn, writable=True)
            else:
                assert policies[thread]["type"] == "readOnly", policies[thread]
                listed = menu(thread).values()
                names = {t["name"] for t in listed}
                assert "ticket_read_file" in names and not names.intersection(
                    {"edit_file","create_file","delegate_tasks","collaboration_request"}), names
                if os.getenv("AGENT_DIRECT_WORKFLOW") == "requirements":
                    tool_result(thread,turn,"inspect-"+turn,"ticket_read_file",{"path":"Service/parcel.go"})
                elif os.getenv("AGENT_DIRECT_WORKFLOW") in ("rea", "rea-runtime"):
                    from ReaInspection import exercise
                    assert label == "directRead"
                    exercise(root, thread, turn, listed, tool_result)
                elif label == "directRead":
                    path = "Service/parcel.go"
                    original = tool_result(thread, turn, "scan-only","ticket_read_file",{"path":path})
                    tool_result(thread,turn,"forbidden","ticket_apply_patch",dict(path=path,
                                expected_version=original["version"],start_line=3,end_line=3,new_text="forbidden"),expect_error=True)
                elif label in ("directChange","directRebuild"):
                    if label == "directChange":
                        tool_result(thread,turn,"create-helper","ticket_create_file",dict(
                            path="Service/extension/helper.go", content="package main\n\nfunc Extra() int { return 42 }\n"))
                    proof = tool_result(thread,turn,"build-helper-"+turn,"ticket_build",dict(
                        system="go",cwd="Service/extension",mode="plugin"))
                    assert proof["exit_code"] == 0 and not proof["reused"], proof
                    if label == "directChange":
                        # An external edit after a real build invalidates the just-issued proof.
                        with (root / "p/Service/extension/main.go").open("ab") as dependency:
                            dependency.write(b"\n// changed externally\n")
                elif label == "directFix":
                    native_order(thread,turn,"debug",direct=True)
                else:
                    assert label == "directFalseClaim"
        elif os.getenv("AGENT_TRACE_PROTOCOL"):
            assert label in ("first", "pair", "left", "right"), label
            # Confirm Qt processed the
            # simulated turn/start before sending the first child tool call.
            send({"id":"ready-" + turn, "method":"fixture/barrier", "params":{}})
            wait("ready-" + turn)
            scope = {"threadId":thread,"turnId":turn}
            summary = "published-summary-" + label
            thought = {"type":"reasoning","id":"thought","summary":[summary],"content":["PRIVATE-FIXTURE"]}
            send({"method":"item/reasoning/summaryTextDelta","params":{**scope,"itemId":"thought","summaryIndex":0,"delta":"published-"}})
            if label == "first":
                wait("qt-saw-live-delta")
            send({"method":"item/completed","params":{**scope,"item":thought}})
            if label == "first":
                wait("qt-saw-live-summary")
            if label == "pair":
                jobs = [{"kind":"read","title":name,"goal":"read "+name,"scope":name+".txt","input":name,"acceptance":"return that marker","budget":8192} for name in ("left","right")]
                call, name, args = "pair", "delegate_tasks", {"tasks":jobs,"public_note":"public-action-pair"}
            else:
                call, name, args = "shared", "read_file", {"path":label+".txt","public_note":"public-action-"+label}
            result = tool(thread, turn, call, name, args)
            assert result["success"], result
            if turn in trace_prompts:
                assert thread not in dynamic
                trace_prompts[turn]["items"].extend([thought, native_item(call,name,args,result["contentItems"][0]["text"])])
        elif label in ("nativeGate", "nativeCancel", "nativeDisconnect", "nativeChild"):
            native_gate(thread, turn, label)
        elif label == "repairProbe":
            send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":{
                "type":"userMessage","id":"repair-feedback","content":[{"type":"text","text":label}]}}})
            wait("seeded-repair-ids")
            # A coordinating main session cannot use a cached worker inspection declaration.
            assert "rea_inspect" not in menu(thread)
            assert not tool(thread,turn,"deny-rea","rea_inspect",{"path":"Service/proof.txt"})["success"]
            impl, tests = json.loads((root / "seeded-repair-ids").read_text())
            def mutate(key, arguments):
                reply = tool(thread, turn, key, "collaboration_request", arguments)
                assert reply["success"], reply
                return json.loads(reply["contentItems"][0]["text"])
            repair = mutate("native-repair", {"action":"reopen","number":impl,"revision":4,"delivery_version":1,
                                             "note":"Independent client got an empty response on the public method."})
            assert repair["number"] == impl and repair["status"] == "returned", repair
            for key in ("native-test-follow-up", "native-reworded-test-follow-up"):
                reused = mutate(key, {"action":"create","peer":"b","title":key,"acceptance":"Test the repaired result"})
                assert reused["existing_ticket"] and reused["number"] == tests and reused["status"] in ("open","accepted"), reused
                assert reused["reuse_reason"] == "original_assignment_for_repair" and reused["acceptance"] == "Run the independent suite", reused
            mark("verified-native-repair-reuse")
            return
        elif label == "receiptProbe":
            send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":{
                "type":"userMessage","id":"ordinary-input","content":[{"type":"text","text":label}]}}})
            bad = {"action":"create","peer":"b","title":"Missing acceptance"}
            refused = tool(thread,turn,"invalid-contract","collaboration_request",bad)
            assert not refused["success"], refused
            # The native item can finish successfully while its result is an application-level rejection.
            for item_id, namespace, name, arguments, status in (
                ("invalid-contract",None,"collaboration_request",bad,"completed"),
                ("failed-retry",None,"collaboration_request",bad,"failed"),
                ("inbox",None,"collaboration_inbox",{"peer":"a"},"completed"),
                ("other-server","fixture","collaboration_request",{"action":"create","peer":"a"},"completed"),
                ("other-action",None,"collaboration_request",{"action":"deliver","peer":"a"},"failed"),
            ):
                item = native_item(item_id,name,arguments,refused["contentItems"][0]["text"],status=="completed",namespace)
                send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":item}})
        elif label == "order":
            isolated_order(thread, turn)
        elif label in ("ordinaryDelegation", "cancelParent"):
            wait("delegate-" + label)
            names = ("child1", "child2") if label == "ordinaryDelegation" else ("stop1", "stop2")
            workers = [threading.Thread(target=assignment, args=(thread, turn, n), daemon=True) for n in names]
            if label == "ordinaryDelegation":
                workers.append(threading.Thread(target=parent_read, args=(thread, turn), daemon=True))
            for worker in workers: worker.start()
            for worker in workers: worker.join(46)
            if stop[turn].is_set(): return
            assert all(not worker.is_alive() for worker in workers)
            if label == "ordinaryDelegation":
                proof = json.loads((root / "returned-parent-proof").read_text())
                assert proof["success"] and "proof from fixture p" in proof["contentItems"][0]["text"]
                for n in names:
                    result = json.loads((root / ("returned-" + n)).read_text())
                    assert result["success"] and json.loads(result["contentItems"][0]["text"])[0]["status"] == "completed"
        elif label == "review":
            if verification_ticket:
                # The verification menu reads the dispatch projection written during turn/started.
                send({"id":"ready-" + turn,"method":"fixture/barrier","params":{}})
                wait("ready-" + turn)
            assert set(menu(thread,turn)) == {"collaboration_inbox","collaboration_request"}
            for forbidden in ("delegate_tasks", "read_file", "create_file", "edit_file", "exec_command", "apply_patch", "rea_inspect"):
                assert not tool(thread, turn, "deny-"+forbidden, forbidden, {})["success"]
            delivery = tool_result(thread, turn, "read-delivery", "collaboration_inbox", {"number":1,"delivery_version":1})
            if verification_ticket:
                assert delivery["number"] == 1 and delivery["note"] == "TestReadOnlySource passed", delivery
                decision = dict(action="sign",number=1,revision=3,note="Verified test receipt")
                assert tool_result(thread,turn,"sign","collaboration_request",decision)["status"] == "signed"
            elif os.getenv("AGENT_NATIVE_WORKFLOW"):
                decision = dict(action="sign",number=1,revision=3,note="checked return value against TestCapacity")
                tool_result(thread,turn,"reject-manifest","collaboration_request",decision,expect_error=True)
                stored = tool_result(thread,turn,"inspect-source","collaboration_inbox",{
                    "number":1,"delivery_version":1,"path":"Service/parcel.go"})
                assert "return 7" in stored["file"]["text"]
                assert tool_result(thread,turn,"approve","collaboration_request",decision)["status"] == "signed"
            else:
                assert (delivery["number"], delivery["delivery_version"], delivery["note"]) == (
                    1, 1, "Service/proof.txt:1 reads proof from fixture p"), delivery
                if os.getenv("AGENT_VERIFY_ISOLATED_EXEC") == "1":
                    stored = tool(thread,turn,"read-attachment","collaboration_inbox",{
                        "number":1,"delivery_version":1,"path":"Service/isolated-receipt.txt"})
                    assert stored["success"] and "candidate from ticket one" in stored["contentItems"][0]["text"], stored
                assert tool(thread,turn,"sign","collaboration_request",{"action":"sign","number":1,"revision":3})["success"]
        else:
            if label == "during":
                wait("sent-parent-proof")
                assert tool(thread,turn,"holder-proof","read_file",{"path":"proof.txt"})["success"]
                mark("holder-read")
            wait("allow-" + label)
            if label == "holdA":
                check_file_permissions(thread, turn, writable=True)
                tool_result(thread, turn, "project-source", "create_file",
                            {"root":"Common", "path":"protocol.md", "content":"project source\n"})
            if label == "parallelB":
                assert policies[thread]["type"] in ("dangerFullAccess", "workspaceWrite"), policies[thread]
                check_external_creation(thread, turn, "q", create_only=policies[thread]["type"] == "workspaceWrite")
            elif label == "holdA":
                # The default project-internal output remains outside A's two assigned roots.
                assert policies[thread]["type"] == "workspaceWrite", policies[thread]
                tool_result(thread, turn, "restricted-output", "create_file",
                            {"path":"@output/restricted.md", "content":"denied"}, expect_error=True)
            if label == "holdB":
                # B has the project root as its workspace, including the default output directory.
                published = tool_result(thread, turn, "publish-report", "create_file",
                                        {"path":"@output/protocol.md", "content":"# 项目输出\n"})
                assert published["ok"] and Path(published["output_path"]) == root / "p/Output/protocol.md", published
            if label in ("child1", "child2"):
                check_file_permissions(thread, turn, writable=False)
                args = {"path":"proof.txt"}
                assert not tool(thread,"foreign","read","read_file",args)["success"]
                assert tool(thread,turn,"read","read_file",args)["success"]
                assert not tool(thread,turn,"read","read_file",args)["success"]
        if stop[turn].is_set(): return
        answer = {"type":"agentMessage","id":"answer-"+turn,"text":"Checked "+label}
        if turn in trace_prompts:
            if label == "first":
                for part in ("Checked ", "first"):
                    send({"method":"item/agentMessage/delta","params":{
                        "threadId":thread,"turnId":turn,"itemId":answer["id"],"delta":part}})
                wait("qt-saw-streamed-answer")
            snapshot = root / (thread + ".json")
            replay = json.loads(snapshot.read_text(encoding="utf-8")) if snapshot.is_file() else []
            completed = trace_prompts.pop(turn)
            completed["items"].append(answer)
            completed["completedAtMs"] = time.time_ns() // 1_000_000
            replay.append(completed)
            snapshot.write_text(json.dumps(replay),encoding="utf-8")
        send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":answer}})
        send({"method":"turn/completed","params":{"threadId":thread,"turn":{"id":turn,"status":"completed"}}})
        if mapped_phase:
            mark("done-" + label)
    except Exception as exc:
        if not stop[turn].is_set():
            with (root / "protocol-failure").open("a", encoding="utf-8") as errors:
                print(label, traceback.format_exc()[-3000:], file=errors)


mark("server-ready")
for line in sys.stdin:
    req = json.loads(line)
    if "id" not in req: continue
    if "method" not in req:
        if req["id"] in replies:
            waiter = replies[req["id"]]
            assert not waiter.is_set() and "error" not in req, req
            waiter.result = req["result"]
            waiter.set()
        elif str(req["id"]).startswith("native-tool-"):
            raise AssertionError("Late or duplicate tool reply: "+req["id"])
        elif spec_phase == "seed" and req["id"] == "seed-barrier":
            assert req["error"]["code"] == -32601
            mark("seed-in-progress")
        elif ((scripted_turns or mapped_phase or requirement_dispatch or verification_ticket or os.getenv("AGENT_TRACE_PROTOCOL") or os.getenv("AGENT_DIRECT_WORKFLOW") or output_prompts)
                and str(req["id"]).startswith(("done-", "ready-"))):
            assert req["error"]["code"] == -32601
            mark(req["id"])
        elif req["id"] == "fixture-resolved-approval":
            raise AssertionError("Resolved RPC received the other prompt owner's decision")
        elif req["id"] == "approval-ready":
            assert req["error"]["code"] == -32601
            mark("approval-ready")
        elif req["id"] == "fixture-first-approval":
            assert req["result"]["decision"] == "accept" and not (root / "human-accepted").exists()
            mark("human-accepted")
        elif req["id"] == "fixture-human-approval":
            assert req["result"]["decision"] == "decline"
            mark("human-declined")
        continue
    method = req["method"]
    with (root / "methods.log").open("a", encoding="utf-8") as trace:
        print(method, file=trace)
    p = req.get("params", {})
    result = {}
    queued = method == "thread/queue/start"
    if method.startswith("thread/queue/"):
        actor = actors.get(p["threadId"])
        try:
            result = queue.request(method,p,actor)
        except UnavailableQueue as exc:
            send({"id":req["id"],"error":exc.error})
            continue
        if (native_skills or missing_fact=="slot") and method=="thread/queue/add" and os.getenv("AGENT_SKILL_MUTATION"):
            assert skill_reads==1
            path = root/"p/old/SKILL.md"
            mutation = os.environ["AGENT_SKILL_MUTATION"]
            if mutation=="delete":
                path.unlink()
            elif mutation=="replace":
                other = path.with_suffix(".pending")
                other.write_bytes(path.read_bytes().replace(b"Private skill body.",b"Changed skill body."))
                other.replace(path)
            else:
                assert mutation=="disable"
            mark("skill-mutated")
        if not queued:
            send({"id":req["id"],"result":result})
            continue
        if missing_fact=="slot":
            from SkillSlotRecovery import before_start
            before_start(root,p["turn"],result["turn"]["clientTurnId"])
        method, p = "turn/start", p["turn"]
    elif method == "turn/start":
        assert "toolOutput" in p or p["threadId"] in dynamic, "Ordinary user submission bypassed admission"
    if spec_phase and method == "turn/start":
        thread = p["threadId"]
        with (root / "spec-starts").open("a", encoding="utf-8") as starts:
            print(spec_phase, file=starts)
        if spec_phase != "seed":
            mark("protocol-failure", "Unexpected turn/start during recovery")
            continue
        item = {"type":"userMessage","id":"native-user","content":p["input"]}
        active_turn = {"id":"frozen-turn","clientTurnId":result["turn"]["clientTurnId"],"status":"inProgress","items":[item]}
        (root / (thread + ".json")).write_text(json.dumps([active_turn]), encoding="utf-8")
        started = {"method":"turn/started","params":{"threadId":thread,"turn":dict(active_turn,items=[])}}
        send(started)
        send({"id":req["id"],"result":{"turn":started["params"]["turn"]}})
        send(started)
        send({"method":"item/completed","params":{"threadId":thread,"turnId":"frozen-turn","item":item}})
        send({"id":"seed-barrier","method":"fixture/barrier","params":{}})
        continue
    if spec_phase and method == "thread/read":
        snapshot = root / (p["threadId"] + ".json")
        if snapshot.exists():
            result = {"thread":{"id":p["threadId"],"turns":json.loads(snapshot.read_bytes()),
                                "status":{"type":"active","activeFlags":[]}}}
    if method == "skills/list":
        assert native_skills or missing_fact=="slot", "Unexpected skills request"
        cwd, = p["cwds"]
        assert Path(cwd)==root/"p" and p["forceReload"] is True, p
        skill_reads += 1
        def skill(name, folder, enabled=True):
            return dict(name=name,path=str(root/"p"/folder/"SKILL.md"),description="Fixture",
                        enabled=enabled,scope="repo")
        skills = [skill("guide","old",not ((root/"skill-mutated").exists() and os.getenv("AGENT_SKILL_MUTATION")=="disable")),skill("disabled","blocked",False),
                  skill("clash","one"),skill("clash","two")]
        result = dict(data=[dict(cwd=cwd,skills=skills,errors=[])])
    if method == "environment/info":
        assert p == {"environmentId": "local"}
        result = {"shell": local_shell("bash", "/fixture/bin/bash"), "cwd": root.as_uri()}
    if method == "config/read":
        folder = Path(p["cwd"]).name
        config = ({"model_catalog_json": str(root / "user-configured.json"),
                   "model_auto_compact_token_limit": 45678} if folder == "q"
                  else {"developer_instructions": f"Fixture policy for {folder}."})
        result = {"config": config, "origins": {}}
    if method in ("thread/start", "thread/resume"):
        assert p["config"]["features.unified_exec"] is True
        assert p["config"]["features.unified_exec_tty"] is False and p["config"]["allow_login_shell"] is False
    if method == "thread/start" and p.get("isolatedDynamicTools"):
        assert p["ephemeral"] is True and p["environments"] == [] and "threadId" not in p
        assert p["sandbox"] == "read-only" and p["approvalPolicy"] == "never"
        assert "mcp_servers.gamesprout_project" not in p["config"]
        assert p["config"]["include_environment_context"] is False and p["baseInstructions"]
        assert p["modelProvider"] == "gamesprout" and "model_catalog_json" not in p["config"]
        parent = p["isolatedParent"]
        assert turns[parent["threadId"]] == parent["turnId"] and parent["threadId"] in actors
        thread = "ephemeral-" + str(next(numbers))
        tools = dynamic[thread] = {d["name"]:d for d in p["dynamicTools"]}
        allowed = {"read_file","list_directory","search_text"}
        if "ticket_build" in tools:
            allowed.add("ticket_build")
            assert tools["ticket_build"]["inputSchema"]["properties"]["mode"]["enum"] == ["test"]
        assert set(tools) == allowed and len(tools) == len(p["dynamicTools"])
        assert all(d["type"] == "function" and not d.get("namespace") for d in tools.values())
        policies[thread] = {"type":"readOnly","networkAccess":False}
        result = dict(thread=dict(id=thread, parentThreadId=parent["threadId"], ephemeral=True, turns=[], status=dict(type="idle")),
                      isolatedDynamicTools=True, instructionSources=[], cwd=p["cwd"], model=p["model"],
                      modelProvider=p["modelProvider"], approvalPolicy=p["approvalPolicy"],
                      approvalsReviewer=p["approvalsReviewer"], sandbox=policies[thread])
        trace_instructions(method, thread=thread, model=p["model"], cwd=p["cwd"], has_base=True,
                           developer=p["developerInstructions"], catalog=None, ephemeral=True, tools=sorted(tools), shell=p["config"]["features.shell_tool"],
                           window=p["config"]["model_context_window"], compact=p["config"]["model_auto_compact_token_limit"],
                           scope=p["config"]["model_auto_compact_token_limit_scope"])
    elif method in ("thread/start","thread/resume"):
        assert p["modelProvider"] == "gamesprout" and "model_catalog_json" not in p["config"]
        assert p["config"]["include_environment_context"] is True
        if p["config"].get("model_context_window") is None:
            for key in ("model_context_window","model_auto_compact_token_limit"):
                assert key not in p["config"], key
        actor = actor_for(output_budget.parent, p)
        thread = p.get("threadId", "thread-" + actor)
        if method == "thread/start":
            functions = catalog(p)
            if definitions:
                assert definitions.keys() == functions.keys()
            definitions = functions
            cache.write_text(json.dumps(definitions), encoding="utf-8")
            schema = functions["export_command"]["inputSchema"]
            assert set(schema["required"]) == {"path","command"} and set(schema["properties"]) == {"path","command","inputs"}, schema
            inputs = schema["properties"]["inputs"]
            assert inputs["type"] == "array" and inputs["items"]["type"] == "string" and inputs["maxItems"] == 64, inputs
        else:
            assert "dynamicTools" not in p
        trace_instructions(method, thread=thread, model=p.get("model"), cwd=p["cwd"], has_base="baseInstructions" in p,
                           runtime_roots=p["runtimeWorkspaceRoots"],
                           developer=p.get("developerInstructions"), catalog=p["config"].get("model_catalog_json"),
                           window=p["config"].get("model_context_window"),
                           compact=p["config"].get("model_auto_compact_token_limit"),
                           scope=p["config"].get("model_auto_compact_token_limit_scope"),
                           shell=p["config"]["features.shell_tool"])
        actors[thread] = actor
        box = {"workspace-write":"workspaceWrite","read-only":"readOnly","danger-full-access":"dangerFullAccess"}[p["sandbox"]]
        result = {"thread":{"id":thread,"turns":[]},"cwd":p["cwd"],"approvalPolicy":p["approvalPolicy"],
                  "approvalsReviewer":p["approvalsReviewer"],"sandbox":{"type":box,"networkAccess":False}}
        if os.getenv("AGENT_TRACE_PROTOCOL") or scripted_turns or ((mapped_phase or output_prompts or spec_phase or verification_direct or read_only or missing_fact or history_pages) and method == "thread/resume"):
            snapshot = root / (thread + ".json")
            if snapshot.is_file():
                result["thread"]["turns"] = json.loads(snapshot.read_text(encoding="utf-8"))
        if (missing_fact=="slot" and method=="thread/resume" and os.getenv("AGENT_ACCEPTANCE_PHASE")=="reconcile-index"
                and not (root/"blocked-index").exists()):
            # The session table is loaded, but the native turn has not yet
            # arrived. Hold only this fixture's own root file until UI retry.
            index=root/"profile/sessions.json"
            assert result["thread"]["turns"][-1]["id"].startswith("retry-")
            index.rename(root/"sessions.held")
            index.mkdir()
            mark("blocked-index")
        if read_only and method=="thread/resume":
            mark("restored-"+result["thread"]["turns"][-1]["id"])
        active = any(turn["status"] == "inProgress" for turn in result["thread"]["turns"])
        result["thread"]["status"] = {"type": "active", "activeFlags": []} if active else {"type": "idle"}
        if method == "thread/resume" and os.getenv("AGENT_DIRECT_WORKFLOW") == "resume" and thread in turns:
            result["thread"]["turns"] = [{"id": turns[thread], "status":"inProgress", "items":[]}]
            result["thread"]["status"] = {"type":"active", "activeFlags":[]}
        if box == "workspaceWrite":
            result["sandbox"]["writableRoots"] = p["runtimeWorkspaceRoots"][1:]
        policies[thread] = result["sandbox"]
        if method == "thread/resume":
            history.resume(p, result["thread"])
    if method in PAGES:
        thread = p["threadId"]
        if native_skills:
            actual = (thread, method, p.get("turnId"))
            assert actual == pending_probe and not p.get("cursor"), (actual, pending_probe)
        result, finished = history.page(method, p)
        send({"id":req["id"],"result":result})
        if native_skills:
            if method == "thread/turns/list":
                pending_probe = (thread, "thread/items/list", history.turns[thread][-2]["id"])
            else:
                # finished describes the entire display page, not this single-turn probe.
                target = history.turns[thread][-2]
                assert not finished and result["nextCursor"] is None
                assert [r["turnId"] for r in result["data"]] == [target["id"]]*2
                assert [r["item"] for r in result["data"]] == target["items"]
                pending_probe = None
            continue
        if finished:
            if spec_phase and any(t["status"] == "inProgress" for t in history.turns[thread]):
                threading.Thread(target=resumed_dispatch,args=(thread,"frozen-turn"),daemon=True).start()
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "resume" and thread in turns:
                send({"id":"ready-direct-resume","method":"fixture/barrier","params":{}})
            if integrity_fixture and thread == "thread-worker1":
                send({"id": "ready-replayed", "method": "fixture/barrier", "params": {}})
        continue
    if method == "turn/start" and not scripted_turns:
        turn = "seed-turn" if os.getenv("AGENT_OUTPUT_SEED") else "turn-" + str(next(numbers))
        if read_only:
            path = root / (p["threadId"]+".json")
            turn = "explore-" + str(1+(len(json.loads(path.read_bytes())) if path.exists() else 0))
        if missing_fact:
            turn = os.environ["AGENT_ACCEPTANCE_PHASE"] + "-" + turn
        if mapped_phase:
            turn = mapped_phase + "-" + turn
        if verification_direct:
            turn = "verify-restart" if os.getenv("AGENT_VERIFY_RESUME") else "verify-first"
        if replay_topology:
            turn = "recovered-topology-turn"
        elif layout_case:
            turn = "layout-" + layout_case + "-turn"
        result.setdefault("turn",{}).update(id=turn,status="inProgress",items=[])
    if native_skills and queued:
        assert skill_reads==2
        thread, message, grant = p["threadId"], p["input"][0], result["turn"]
        facts = host_state(output_budget.parent, "budget/sessions.json")["agents"][actors[thread]]["pinnedContext"]
        assert facts["allow_plan"] is True and not facts.get("verificationOnly") and not facts.get("isolated_work_order")
        if first_grant is None:
            assert message["text"]=="Explain $guide ", message
            _, skill = p["input"]
            assert skill["type"]=="skill" and skill["name"]=="guide"
            assert Path(skill["path"]) == root/"p/old/SKILL.md",skill
            trace_instructions(method,thread=thread,label="picked")
            first_grant = dict(grant,status="completed",items=skill_items(p["input"],"picked"))
            # Lose the RPC reply. Only the bound turn/started proves this grant.
            send(dict(method="turn/started",params=dict(threadId=thread,turn=grant)))
            # A late notification from an unrelated submission cannot invalidate the accepted turn.
            wrong = dict(grant,id="late-foreign",clientTurnId="not-this-grant")
            send(dict(method="turn/started",params=dict(threadId=thread,turn=wrong)))
            send(dict(method="item/completed",params=dict(threadId=thread,turnId=wrong["id"],
                      item=dict(type="agentMessage",id="alien",text="foreign-answer"))))
            for who, state, label in ((turn,"pending","plan-first"),("foreign","pending","bad-plan"),
                                       (turn,"invalid","bad-plan"),(turn,"inProgress","plan-next")):
                send(dict(method="turn/plan/updated",params=dict(threadId=thread,turnId=who,
                          plan=[dict(step=label,status=state)])))
            for item in first_grant["items"]:
                send(dict(method="item/completed",params=dict(threadId=thread,turnId=turn,item=item)))
            send(dict(method="turn/completed",params=dict(threadId=thread,turn=dict(grant,status="completed"))))
        elif message["text"] == "Contradict this grant":
            assert len(p["input"]) == 1 and not turns
            turns[thread] = turn
            send({"id":req["id"],"result":{"turn":grant}})
            # A second native turn claiming the same submission must invalidate
            # this claim and interrupt the active turn, not complete it.
            send(dict(method="turn/started",params=dict(threadId=thread,turn=dict(grant,id="late-conflict"))))
        else:
            assert message["text"]=="Explain $guide " and len(p["input"])==1, message
            assert first_grant["clientTurnId"] != grant["clientTurnId"]
            trace_instructions(method,thread=thread,label="plain")
            # A foreign notification and an unrelated RPC result must not consume
            # the second grant. Both messages have identical text and distinct
            # clientTurnId values. Only the matching native identity proves admission.
            foreign = dict(grant,id="unrelated-start",clientTurnId=first_grant["clientTurnId"])
            send(dict(method="turn/started",params=dict(threadId=thread,turn=foreign)))
            send(dict(method="item/completed",params=dict(threadId=thread,turnId=foreign["id"],
                      item=dict(type="agentMessage",id="reply",text="foreign-answer"))))
            later = dict(grant,id="later-other-grant",clientTurnId="unrelated-claim",status="completed",
                         items=skill_items(p["input"],"wrong-later-turn"))
            history.turns[thread] = [first_grant,dict(grant,status="completed",items=skill_items(p["input"],"plain")),later]
            pending_probe = (thread,"thread/turns/list",None)
            send({"id":req["id"],"result":{"turn":foreign}})
        continue
    send({"id":req["id"],"result":result})
    if method == "thread/settings/update":
        thread = p["threadId"]
        policies[thread] = p["sandboxPolicy"]
        send({"method":"thread/settings/updated","params":{"threadId":thread,"threadSettings":{
            k:p[k] for k in ("cwd","approvalPolicy","approvalsReviewer","sandboxPolicy")}}})
    elif method == "turn/start":
        if os.getenv("AGENT_OUTPUT_REFUSAL"):
            mark("protocol-failure","Draft mismatch reached turn/start")
            continue
        thread = p["threadId"]
        if scripted_turns:
            threading.Thread(target=exercise_turn, args=(root, thread, p, send, tool_result, wait), daemon=True).start()
            continue
        if thread in dynamic:
            assert set(p) == {"threadId","input","environments"} and p["environments"] == []
            text, = p["input"]
            assert text["type"] == "text"
            label = classify(text["text"])
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "managed-command":
                label = {"任务：tester":"managedTester","任务：reader":"managedReader"}[text["text"].splitlines()[0]]
            policies_now = host_state(root / "profile", "budget/sessions.json")["agents"]
            actor, = [key for key,row in policies_now.items()
                      if row.get("thread")==thread and row["role"] in ("read","test")]
            active = {key:policies_now[key] for key in (actor,"guardian/"+actor) if key in policies_now}
            trace_instructions(method,thread=thread,ephemeral=True,label=label,automatic=False,
                               active_bindings=active)
            turns[thread] = turn
            stop[turn] = threading.Event()
            send({"method":"turn/started","params":{"threadId":thread,"turn":result["turn"]}})
            threading.Thread(target=execute,args=(thread,turn,label),daemon=True).start()
            continue
        context = p["additionalContext"]["gamesprout_session"]
        settings = p.get("collaborationMode", {}).get("settings", {})
        terminal_rules = settings.get("developer_instructions", "")
        if os.name != "nt":
            assert "$LASTEXITCODE" not in terminal_rules
            assert "SBX_NONET_ACTIVE" not in terminal_rules
        metadata = {"runtime_roots": p["runtimeWorkspaceRoots"]}
        if requirement_dispatch:
            registry = host_state(root / "profile", "budget/sessions.json")
            owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
            assert "spec-rev-" not in terminal_rules
            metadata["spec"] = owner["pinnedContext"].get("project_spec")
            if "toolOutput" in p:
                event = json.loads(p["toolOutput"]["output"])
                metadata["stage"] = event["kind"] + "-" + str(event["number"]-1)
            else:
                metadata["stage"] = p["input"][0]["text"]
        if output_prompts and p.get("input") and (output_case := output_prompts.get(p["input"][0]["text"])):
            facts = output_facts(thread)
            # The same bare "继续" also resumes the unrelated interrupted document at startup.
            resume_map = output_case == "outputRestored" and (root / "map-staged").exists()
            if resume_map:
                output_case = "outputMap"
            if output_case in required_parts:
                assert facts["output_parts"] and facts["output_parts_required"]
                assert "next_part" not in terminal_rules and "part=1" not in terminal_rules
                if resume_map or output_case == "outputHtml" or (output_case == "outputRestored" and not os.getenv("AGENT_OUTPUT_SEED")):
                    progress = facts["output_draft"]
                    expected = html_opening() if output_case == "outputHtml" else "<p>恢复"
                    path = "@output/plan.html" if output_case == "outputHtml" else "@output/restored.html"
                    if resume_map:
                        expected, path = map_opening, (root / "map-staged").read_text(encoding="utf-8")
                        assert path == "@output/" + facts["output_filename"]
                    assert progress == {"path":path,"next_part":2,"utf16_units":len(expected.encode("utf-16-le"))//2,
                                        "tail":expected.encode("utf-16-le")[-512:].decode("utf-16-le")}, progress
                else:
                    assert "output_draft" not in facts
            else:
                assert "next_part" not in terminal_rules and "output_draft" not in facts
            metadata.update(output_case=output_case, sandbox=p["sandboxPolicy"], approval=p["approvalPolicy"],
                            task_id=facts["task_id"],
                            output_facts={k:v for k,v in facts.items() if k.startswith("output_") or k in ("sandbox","native_commands")})
        if os.getenv("AGENT_DIRECT_WORKFLOW"):
            registry = host_state(root / "profile", "budget/sessions.json")
            owner, = [a for a in registry["agents"].values() if a.get("thread") == thread]
            metadata["binding"] = owner["pinnedContext"].get("session_work")
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "coordinator-output":
                assert p["sandboxPolicy"]["type"] == "readOnly" and p["approvalPolicy"] == "never"
                metadata["publishing"] = owner["pinnedContext"]["output_writable"]
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "requirements":
                facts = owner["pinnedContext"]
                assert not any(marker in terminal_rules for marker in ("QA_FIRST","QA_SECOND","QA_FOREIGN"))
                # Meter one deterministic offline receipt per real host submission,
                # using the same packaged accounting module and binding as the relay.
                from NativeToolsFixture import _module
                usage = _module(root/"profile/budget/task_usage.py")
                billing = usage.identity(facts)
                assert usage.binding(facts)[0] and not facts.get("billing_ticket")
                ledger = usage.Ledger(root/"requirement-usage.jsonl")
                model, at = "deepseek-flash", 1797249141
                token = ledger.reserve(billing,model,(0,0,-1),False,6000,500,at)
                totals = ledger.finish(token,dict(time_unix=at,model=model,input=6000,cached=0,output=500))
                metadata.update(spec=facts.get("project_spec"), resume=facts.get("requirement_resume"),
                                billing=billing,total=totals["cost_nano_cny"],requests=totals["requests"],
                                task_id=facts.get("task_id"),prompt=p["input"][0]["text"])
            if os.getenv("AGENT_DIRECT_WORKFLOW") == "additional-directories":
                metadata.update(policy=p["sandboxPolicy"])
        trace_instructions(method, thread=thread, model=p.get("model"), mode_model=settings.get("model"),
                           context=json.loads(context["value"]), automatic="toolOutput" in p, **metadata)
        turns[thread] = turn
        stop[turn] = threading.Event()
        send({"method":"turn/started","params":{"threadId":thread,"turn":result["turn"]}})
        if os.getenv("AGENT_UI_REPLAY"):
            from UiReplay import emit_commands
            threading.Thread(target=emit_commands, args=(thread, turn, p["input"][0]["text"], root,
                                                        send, wait, stop[turn], tool), daemon=True).start()
            continue
        if "toolOutput" in p:
            assert policies[thread]["type"] == "readOnly", policies[thread]
            assert p["input"] == [] and p["turnTrigger"] == p["toolOutput"]["name"] == "gamesprout_collaboration_event"
            envelope = json.loads(p["toolOutput"]["output"])
            assert envelope["requester"] != envelope["responder"] and envelope["revision"] > 0
            label = {"review": "review", "execute": "order"}[envelope["kind"]]
            if (verification_ticket or missing_fact) and label == "order":
                assert all(part in terminal_rules.lower() for part in (
                    "ticket_build", "mode=test", "do not write", "collaboration_request")), terminal_rules
                if missing_fact:
                    with (root/"handoff-events.jsonl").open("a",encoding="utf-8") as stream:
                        print(json.dumps(dict(turn=turn,thread=thread,event=envelope)),file=stream)
                    if envelope.get("reconcile"):
                        label="handoff-check"
            elif label == "order":
                assert all(part in terminal_rules.lower() for part in (
                    "menu includes ticket_checkpoint", "proactively", "host may require it",
                    "published next action", "concrete reason", "successful receipt binds",
                    "wait for that receipt", "next round's menu")), terminal_rules
                assert all(part in terminal_rules.lower() for part in (
                    "current menu's grouping rules", "make decisions separately",
                    "wait for receipts before dependent calls")), terminal_rules
            else:
                assert "ticket_checkpoint" not in terminal_rules and all(part in terminal_rules for part in (
                    "collaboration_inbox", "delivery", "sign", "return")), terminal_rules
        else:
            prompt = p["input"][0]["text"]
            if mixed_question:
                assert queued and result["turn"]["clientTurnId"] and p["clientUserMessageId"]
                label = {"为什么失败：请修改 main.cpp":"1", "为什么失败？请再查看日志":"2",
                         "为什么失败：请再解释一下":"3", "为什么失败：只运行已有的测试":"4",
                         "为什么失败: 请导出报告到 result.md":"5", "为什么失败：请把报告导出到 second.md":"6",
                         "为什么失败？请将报告导出到 third.md":"7","为什么失败\n请查看日志":"8",
                         "严禁修改代码，分析项目":"9","为什么失败？请把 `main.cpp` 修改成新版本":"10",
                         "只运行本项目的单元测试，详见 README.md":"11","不得修改代码，分析项目":"12",
                         "为什么失败？请查看日志":"13",
                         "严禁做任何代码修改。":"14",
                         "禁止以任何方式修改代码。":"15",
                         "禁止直接或间接修改代码。":"16",
                         "只运行本项目的所有单元测试，详见 README.md":"17",
                         "为什么失败？把 `a.py` 修改好":"18",
                         "为什么失败？把 `src/User.cpp` 改为 2。":"19",
                         "为什么失败\n把 `a.js` 修改好":"20",
                         "为什么失败？请说明“请修改 main.cpp”这句话是什么意思":"21"}[prompt]
                item = dict(type="userMessage",id="user-"+turn,clientId=p["clientUserMessageId"],content=p["input"])
                send(dict(method="item/completed", params=dict(threadId=thread,turnId=turn,item=item)))
            elif missing_fact or read_only:
                assert queued and p["clientUserMessageId"] and result["turn"]["clientTurnId"]
                label = turn if read_only else "missing-" + missing_fact
                user_item = dict(type="userMessage",id="user-"+turn,clientId=p["clientUserMessageId"],content=p["input"])
                send(dict(method="item/completed",params=dict(threadId=thread,turnId=turn,item=user_item)))
                trace_prompts[turn] = dict(result["turn"],status="completed",startedAtMs=time.time_ns()//1_000_000,
                                           items=[user_item])
            elif verification_direct:
                label = {verification_request:"verify", "继续":"recheck"}[prompt]
            elif os.getenv("AGENT_DIRECT_WORKFLOW") == "managed-command":
                label = {"请用终端执行 python 脚本。":"managedCommand","请导出摘要。":"managedExport",
                         "你好":"managedChat","任务：tester":"managedTester",
                         "任务：reader":"managedReader"}[prompt.splitlines()[0]]
            elif os.getenv("AGENT_DIRECT_WORKFLOW") == "requirements" and metadata.get("resume"):
                label = "directResumeSelected"
            elif os.getenv("AGENT_DIRECT_WORKFLOW") == "requirements" and not metadata["binding"]:
                label = {"我们讨论一下接口 B 的命名。":"topicB", "继续":"topicBContinue"}[prompt]
            elif os.getenv("AGENT_DIRECT_WORKFLOW") == "coordinator-output":
                label = {"你好":"leadChat", "请导出摘要到 brief.md。":"leadExport"}[prompt]
                # The queue claim confirms admission. The native item supplies the visible user message.
                assert queued and result["turn"]["clientTurnId"] and p["clientUserMessageId"]
                user_item = dict(type="userMessage", id="user-" + turn,
                                 clientId=p["clientUserMessageId"], content=p["input"])
                send(dict(method="item/completed", params=dict(threadId=thread, turnId=turn, item=user_item)))
            elif os.getenv("AGENT_DIRECT_WORKFLOW"):
                label = {"只分析 Service 目录，不修改文件。":"directRead",
                         "只读分析 Service/sample data.bin，使用 REA，禁止修改文件。":"directRead",
                         "在 Service/extension 里新增一个 Go 函数并构建":"directChange",
                         "接着做":"directRebuild",
                         "修复 Service/parcel.go 编译失败，先复现再修复并运行单元测试":"directFalseClaim",
                         "继续":"directFix","你好":"directChat"}[prompt]
            else:
                label = metadata.get("output_case") or classify(prompt)
            if label in output_prompts.values() or label in ("directChat", "managedChat", "managedReader", "managedExport"):
                assert all(name in terminal_rules for name in ("read_file", "list_directory", "search_text")), terminal_rules
                assert "ticket_read_file" not in terminal_rules and "work_state.workflow" not in terminal_rules
            if label == "directRead":
                assert "ticket_read_file" in terminal_rules and "work_state.workflow" in terminal_rules
            if os.getenv("AGENT_TRACE_PROTOCOL") and label in ("first", "pair"):
                user_item = {"type":"userMessage","id":"user-" + turn,"content":[{"type":"text","text":prompt}]}
                send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":user_item}})
                trace_prompts[turn] = dict(id=turn, status="completed", startedAtMs=time.time_ns() // 1_000_000,
                                           items=[user_item])
        if requirement_dispatch:
            label = metadata["stage"]
        if mapped_phase:
            from NativeHistoryFixture import external_item
            item = (external_item(p["toolOutput"], "event-" + turn) if "toolOutput" in p else
                    dict(type="userMessage", id="user-" + turn, content=p["input"]))
            trace_prompts[turn] = dict(result["turn"], status="completed", startedAtMs=time.time_ns() // 1_000_000,
                                       items=[item])
            send({"method":"item/completed","params":{"threadId":thread,"turnId":turn,"item":item}})
        threading.Thread(target=execute,args=(thread,turn,label),daemon=True).start()
    elif method == "turn/interrupt":
        thread = p["threadId"]
        turn = p["turnId"]
        assert turns.get(thread) == turn, (thread, turn, turns)
        if native_skills:
            mark("grant-conflict-interrupted")
        else:
            stop[turn].set()
        send({"method":"turn/completed","params":{"threadId":thread,"turn":{"id":turn,"status":"interrupted"}}})
