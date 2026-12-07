"""Private desktop Responses relay. Only the configured upstream can receive requests."""
import http.client
import hashlib
import io
import json
import os
from pathlib import Path
import secrets
import select
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


def encode(obj):
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode()


write_lock = threading.Lock()


def event(**fields):
    with write_lock:
        print(json.dumps(fields, ensure_ascii=True, separators=(",", ":")), flush=True)


def connection(url, timeout=40):
    cls = http.client.HTTPSConnection if url.scheme == "https" else http.client.HTTPConnection
    return cls(url.hostname, url.port, timeout=timeout)


class LocalAdmission:
    """Share the single local model slot between ordinary agents and authenticated reviewers."""
    def __init__(self, max_requests=8, max_seconds=12, tool_grace=1.5):
        self.condition = threading.Condition()
        self.waiters = []
        self.active = None
        self.last_reviewer = False
        self.owner = None
        self.completed = 0
        self.deadline = self.hold_until = 0
        self.max_requests, self.max_seconds, self.tool_grace = max_requests, max_seconds, tool_grace

    def enter(self, thread, disconnected, reviewer=False, family=None, project=None, serial=False):
        ticket = (thread, reviewer, object())
        with self.condition:
            self.waiters.append(ticket)
            self.condition.notify_all()
            try:
                while not disconnected():
                    now = time.monotonic()
                    if self.active is None:
                        warm = self.completed < self.max_requests and now < min(self.deadline, self.hold_until)
                        pending_review = next((w for w in self.waiters if w[1]), None)
                        ordinary = [w for w in self.waiters if not w[1]]
                        if pending_review and (not self.last_reviewer or not ordinary):
                            next_up = pending_review
                            warm = False
                        elif warm:
                            next_up = next((w for w in self.waiters if w[0] == self.owner), None)
                        else:
                            next_up = next((w for w in ordinary if w[0] != self.owner), ordinary[0])
                        if next_up is ticket:
                            if not warm:
                                self.owner, self.completed = thread, 0
                            self.active = ticket
                            self.last_reviewer = reviewer
                            return ticket
                    self.condition.wait(.1)
            finally:
                self.waiters.remove(ticket)
                self.condition.notify_all()
        return None

    def leave(self, ticket, keep_warm):
        with self.condition:
            if self.active is not ticket:
                raise RuntimeError("错误的模型请求占用记录")
            self.active = None
            if keep_warm and not self.last_reviewer:
                now = time.monotonic()
                if self.completed == 0:
                    # Charge the time slice after the initial (possibly multi-minute) prefill.
                    self.deadline = now + self.max_seconds
                self.completed += 1
                self.hold_until = now + self.tool_grace
            else:
                self.hold_until = 0
            self.condition.notify_all()


class RemoteAdmission:
    """Keep a review family exclusive, and share one slot across a serial project."""
    def __init__(self):
        self.condition = threading.Condition()
        self.waiters = []
        self.active = set()

    def enter(self, thread, disconnected, reviewer=False, family=None, project=None, serial=False):
        ticket = (thread, family, project, serial, object())
        def conflicts(other):
            return family == other[1] or (project and project == other[2] and (serial or other[3]))
        with self.condition:
            self.waiters.append(ticket)
            self.condition.notify_all()
            try:
                while not disconnected():
                    earlier = self.waiters[:self.waiters.index(ticket)]
                    if not any(map(conflicts, self.active)) and not any(map(conflicts, earlier)):
                        self.active.add(ticket)
                        return ticket
                    self.condition.wait(.1)
            finally:
                self.waiters.remove(ticket)
                self.condition.notify_all()
        return None

    def leave(self, ticket, keep_warm):
        with self.condition:
            self.active.remove(ticket)
            self.condition.notify_all()


def client_tool(item):
    return isinstance(item, dict) and item.get("type") in ("function_call", "custom_tool_call", "local_shell_call")


class ToolSelectionError(ValueError):
    """The model selected an operation or arguments outside this round's published tools."""


def check_coordinator_output(items, allowed, terminal=True, work_args=None, checkpoint_choices=None, checkpoint_calls=None):
    completed_call = False
    if checkpoint_choices is not None and checkpoint_calls is None:
        checkpoint_calls = set()
    for item in items:
        if not isinstance(item, dict):
            raise ValueError("模型返回了无效的输出项")
        kind = item.get("type")
        if kind in ("message", "reasoning", "compaction"):
            continue
        name = item.get("name", "")
        namespace = item.get("namespace") or ""
        if kind == "function_call" and (namespace, name) in allowed:
            if checkpoint_choices is not None:
                call_id = item.get("call_id")
                if isinstance(call_id, str) and call_id:
                    checkpoint_calls.add(call_id)
                elif terminal:
                    raise ToolSelectionError("工单检查点缺少调用标识")
                if len(checkpoint_calls) > 1:
                    raise ToolSelectionError("一次工单检查点只能选择一个后续动作")
            if terminal:
                try:
                    args = json.loads(item.get("arguments") or "null")
                except (TypeError,ValueError):
                    raise ToolSelectionError("工单工具调用参数不是有效 JSON") from None
                if item.get("status") in ("incomplete", "in_progress") or not isinstance(args, dict):
                    raise ToolSelectionError("协调工具调用参数不完整，未提交给执行器")
                if work_args and (args != work_args or not all(type(v) is int for v in args.values())):
                    raise ToolSelectionError("工单首次读取的编号或交付版本与原生事件不符")
                if checkpoint_choices is not None and (
                    name.removeprefix("mcp__gamesprout_project__") != "ticket_checkpoint" or
                    not isinstance(args.get("next"),str) or args["next"] not in checkpoint_choices or
                    set(args) != {"next","reason"} or not isinstance(args["reason"],str) or
                    not 1 <= len(args["reason"].strip()) <= 500):
                    raise ToolSelectionError("工单下一步必须使用本次取证检查点允许的动作并给出具体理由")
                completed_call = True
            continue
        raise ToolSelectionError(f"该会话本轮未开放工具 {(namespace + '.' if namespace else '')}{name or kind}")
    return completed_call


def coordinator_stream(response, allowed, work_args=None, checkpoint_choices=None, inspect_record=None):
    # Validate an entire SSE event before releasing any of it to the native
    # executor. Providers can split a JSON record over several data lines.
    packet, data, called = [], [], False
    checkpoint_calls = set()
    for line in response:
        packet.append(line)
        if line.startswith(b"data:"):
            data.append(line[5:].strip())
        if line.rstrip(b"\r\n"):
            continue
        if data and data != [b"[DONE]"]:
            record = json.loads(b"\n".join(data))
            if not isinstance(record, dict):
                raise ValueError("模型返回了无效的流事件")
            if "response" in record and not isinstance(record["response"],dict):
                raise ValueError("模型流快照不是 Responses 对象")
            if "item" in record:
                called |= check_coordinator_output([record["item"]], allowed,
                    record.get("type") == "response.output_item.done", work_args, checkpoint_choices, checkpoint_calls)
            # Strata's prefill heartbeat includes the current output snapshot.
            # The open tool's name is known, but its JSON arguments can still be a prefix.
            provisional = record.get("type") in ("response.created", "response.in_progress", "response.queued")
            for item in (record.get("response") or {}).get("output") or []:
                finished = not provisional or item.get("status") == "completed"
                called |= check_coordinator_output([item], allowed, finished, work_args, checkpoint_choices, checkpoint_calls)
            if (work_args or checkpoint_choices) and not called and record.get("type") == "response.completed":
                raise ToolSelectionError("模型缺少宿主要求的工单工具调用")
            if inspect_record:
                inspect_record(record)
        elif (work_args or checkpoint_choices) and not called and data == [b"[DONE]"]:
            raise ValueError("模型结束前缺少宿主要求的工单工具调用")
        yield from packet
        packet, data = [], []
    if data or (work_args or checkpoint_choices) and not called:
        raise ValueError("模型返回了不完整的协调回合事件")


MAX_GOVERNED_RESPONSE = 2 * 1024 * 1024
TICKET_QUERIES = frozenset({"ticket_read_draft","ticket_find_files","ticket_list_directory","ticket_read_file","ticket_search_text"})
MAX_INSPECT_CALLS = 8


def validate_governed(body, streaming, allowed, required_checkpoint, choices_by_tool, single_call):
    """Validate the final snapshot and any earlier executable SSE items before publishing even one byte."""
    identities, finished_calls, done_ids = {}, {}, set()
    argument_streams = {}
    completed = None

    def observe(item, final=False):
        if not client_tool(item):
            return
        key = item.get("call_id")
        name = item.get("namespace") or "", item.get("name")
        if not isinstance(key,str) or not key:
            raise ToolSelectionError("模型工具调用缺少调用标识")
        if identities.setdefault(key,name) != name:
            raise ToolSelectionError("模型在同一调用标识上修改了工具")
        if final:
            # check_coordinator_output has already verified the JSON object and current menu.
            args = json.loads(item["arguments"])
            if key in finished_calls and finished_calls[key] != args:
                raise ToolSelectionError("模型在已完成的工具调用上修改了参数")
            finished_calls[key] = args
            if name[1].removeprefix("mcp__gamesprout_project__") == "ticket_checkpoint":
                check_coordinator_output([item], allowed, checkpoint_choices=choices_by_tool.get(name,set()))

    def snapshot(result):
        nonlocal completed
        if completed is not None or not isinstance(result,dict) or result.get("status") != "completed" or not isinstance(result.get("output"),list):
            raise ValueError("未收到唯一完整的工单推理结果")
        completed = result
        calls = [i for i in result["output"] if client_tool(i)]
        for item in calls:
            observe(item,True)
        ids = [item["call_id"] for item in calls]
        if len(ids) != len(set(ids)) or set(ids) != identities.keys():
            raise ToolSelectionError("工单流中的工具调用与最终结果不一致")
        names = [item["name"].removeprefix("mcp__gamesprout_project__") for item in calls]
        if "ticket_checkpoint" in names and len(calls) != 1:
            raise ToolSelectionError("改选工单下一步时只能单独调用检查点")
        if len(calls) > 1 and (single_call or not all(n in TICKET_QUERIES for n in names)):
            raise ToolSelectionError("本轮仅允许一个动作；只有取证阶段可以组合只读查询")
        if len(calls) > MAX_INSPECT_CALLS:
            raise ToolSelectionError(f"取证批次最多允许 {MAX_INSPECT_CALLS} 项只读查询")
        for key,parts in argument_streams.values():
            if parts is not None:
                try:
                    same = json.loads("".join(parts)) == finished_calls.get(key)
                except ValueError:
                    same = False
                if not same:
                    raise ToolSelectionError("模型流式工具参数与最终结果不一致")

    def inspect(record):
        kind = record.get("type")
        if completed is not None or kind in ("error","response.failed","response.incomplete"):
            raise ValueError("工单推理流已失败、截断或在终止后继续发送数据")
        if "item" in record:
            final = kind == "response.output_item.done"
            observe(record["item"],final)
            if final and client_tool(record["item"]):
                key = record["item"]["call_id"]
                if key in done_ids:
                    raise ToolSelectionError("工单流重复提交了相同的工具调用")
                done_ids.add(key)
            item = record["item"]
            if kind == "response.output_item.added" and client_tool(item) and item.get("id"):
                if item["id"] in argument_streams:
                    raise ToolSelectionError("模型复用了流式工具项标识")
                argument_streams[item["id"]] = (item["call_id"],None)
        if kind in ("response.function_call_arguments.delta","response.function_call_arguments.done"):
            stream = argument_streams.get(record.get("item_id"))
            if not stream:
                raise ToolSelectionError("工具参数没有对应的已注册工具调用")
            key,parts = stream
            if kind.endswith(".delta"):
                if not isinstance(record.get("delta"),str):
                    raise ValueError("模型流式工具参数格式无效")
                if parts is None:
                    parts = []
                    argument_streams[record["item_id"]] = (key,parts)
                parts.append(record["delta"])
            else:
                try:
                    args = json.loads(record.get("arguments",""))
                except (TypeError,ValueError):
                    raise ToolSelectionError("模型工具参数结束事件无效") from None
                if not isinstance(args,dict) or key in finished_calls and finished_calls[key] != args:
                    raise ToolSelectionError("工具参数与结束事件不一致")
                finished_calls[key] = args
        result = record.get("response") or {}
        if kind == "response.completed":
            snapshot(result)
        else:
            for item in result.get("output") or []:
                observe(item,item.get("status") == "completed")

    if streaming:
        for _ in coordinator_stream(io.BytesIO(body), allowed, checkpoint_choices=required_checkpoint, inspect_record=inspect):
            pass
        if completed is None:
            raise ValueError("工单推理流中断，未收到结束事件")
    else:
        result = json.loads(body)
        if not isinstance(result,dict):
            raise ValueError("工单推理未返回 Responses 对象")
        called = check_coordinator_output(result.get("output") or [],allowed,checkpoint_choices=required_checkpoint)
        if required_checkpoint and not called:
            raise ToolSelectionError("模型缺少宿主要求的工单工具调用")
        snapshot(result)


def collaboration_event(item):
    # The desktop starts a turn with Codex's native out-of-band toolOutput.
    # Ordinary tool receipts always belong to a model-issued call.
    return (isinstance(item, dict) and item.get("type") == "function_call_output"
            and item.get("name") == "gamesprout_collaboration_event" and not item.get("call_id"))


def request_turn(req):
    metadata = (req.get("client_metadata") or {}).get("x-codex-turn-metadata")
    return json.loads(metadata) if isinstance(metadata, str) else {}


def starts_user_turn(req):
    turn = request_turn(req)
    if turn.get("request_kind") not in (None, "turn") or turn.get("thread_source") == "thread_title":
        return False
    items = req.get("input", [])
    if isinstance(items, str):
        return bool(items.strip())
    for item in reversed(items):
        kind = item.get("type", "")
        if kind.endswith(("_call", "_output")) or kind == "compaction" or item.get("role") == "assistant":
            return False
        if item.get("role") != "user":
            continue
        origin = item.get("internal_chat_message_metadata_passthrough") or {}
        if origin.get("content_item_kinds"):
            if not any(k.startswith("user.") for k in origin["content_item_kinds"]):
                continue
            return not turn.get("turn_id") or not origin.get("turn_id") or turn["turn_id"] == origin["turn_id"]
        # Older wire formats omit provenance and send their environment and AGENTS.md as user items.
        content = item.get("content", [])
        parts = [{"text": content}] if isinstance(content, str) else content
        wrappers = ("<environment_context>", "# AGENTS.md instructions for ", "<agent_runtime_context>", "<turn_aborted>")
        if any(p.get("type") == "input_image" or p.get("text", "").strip()
               and not p["text"].lstrip().startswith(wrappers) for p in parts):
            return True
    return False


def first_dispatch_inbox(req, context):
    """Require a receipt on the current host-assigned turn, independent of earlier work on the thread."""
    items, turn = req.get("input"), request_turn(req)
    if (not isinstance(items, list) or turn.get("request_kind") not in (None, "turn")
            or turn.get("thread_source") == "thread_title"):
        return None
    for start in range(len(items) - 1, -1, -1):
        item = items[start]
        if collaboration_event(item):
            break
        if item.get("type") == "compaction" or item.get("role") == "user" and not host_context_item(item):
            return None
    else:
        return None
    boundary = dispatch_boundary(item)
    kind = boundary.get("kind")
    actor = {"execute": "responder", "review": "requester"}.get(kind)
    number, revision = boundary.get("number"), boundary.get("revision")
    origin = (item.get("internal_chat_message_metadata_passthrough") or {}).get("turn_id")
    if (not actor or type(number) is not int or number <= 0 or type(revision) is not int or revision <= 0
            or not context.get("session_id") or boundary.get(actor) != context["session_id"]
            or not context.get("project_id") or boundary.get("project") != context["project_id"]
            or origin and turn.get("turn_id") and origin != turn["turn_id"]):
        raise ValueError("原生工单事件的身份、编号或执行回合无效")
    args = {"number": number}
    if kind == "review":
        version = boundary.get("delivery_version")
        if type(version) is not int or version <= 0:
            raise ValueError("验收事件缺少有效交付版本")
        args["delivery_version"] = version
    calls = set()
    for current in items[start+1:]:
        current_origin = (current.get("internal_chat_message_metadata_passthrough") or {}).get("turn_id")
        if origin and current_origin and origin != current_origin:
            continue
        key, item_type = current.get("call_id"), current.get("type")
        if not isinstance(key, str) or not key:
            continue
        if (item_type == "function_call" and current.get("status") not in ("in_progress","incomplete")
                and (current.get("namespace") or "") in ("","functions","mcp__gamesprout_project")
                and current.get("name","").removeprefix("mcp__gamesprout_project__") == "collaboration_inbox"):
            try:
                actual = json.loads(current.get("arguments",""))
            except (TypeError,ValueError):
                continue
            if actual == args and all(type(v) is int for v in actual.values()):
                calls.add(key)
        elif key in calls and item_type == "function_call_output":
            return None
    return args


def host_response(model, suffix, output, stream, item_events=()):
    response = {"object":"response", "id":"resp_"+suffix, "created_at":int(time.time()), "model":model,
                "status":"completed", "output":output, "usage":{"input_tokens":0,"output_tokens":0,"total_tokens":0}}
    created = {**response,"status":"in_progress","output":[],"usage":None}
    if not output:
        response["end_turn"] = True
    if not stream:
        return "application/json", encode(response)
    events = [("response.created",{"response":created}), *item_events, ("response.completed",{"response":response})]
    packets = [b"event: " + kind.encode() + b"\ndata: " + encode({"type":kind,"sequence_number":i,**fields}) + b"\n\n"
               for i,(kind,fields) in enumerate(events)]
    return "text/event-stream", b"".join(packets) + b"data: [DONE]\n\n"


def host_inbox_response(model, binding, tool, arguments, stream):
    # Resending the same authenticated event reuses its read-only call ID. A native resume gets a new event.
    suffix = hashlib.sha256(encode(binding)).hexdigest()[:32]
    namespace, name = tool
    item = {"type":"function_call", "id":"fc_"+suffix, "call_id":"call_"+suffix,
            "name":name, "arguments":encode(arguments).decode(), "status":"completed"}
    if namespace:
        item["namespace"] = namespace
    offset = {"output_index":0,"item_id":item["id"]}
    events = [("response.output_item.added", {"output_index":0, "item":{**item, "arguments":"", "status":"in_progress"}}),
              ("response.function_call_arguments.delta", {**offset, "delta":item["arguments"]}),
              ("response.function_call_arguments.done", {**offset,"arguments":item["arguments"]}),
              ("response.output_item.done", {"output_index":0,"item":item})]
    return host_response(model,suffix,[item],stream,events)


TICKET_TOOLS = frozenset({
    "ticket_list_directory", "ticket_find_files", "ticket_search_text", "ticket_read_file",
    "ticket_create_file", "ticket_apply_patch", "ticket_read_draft", "ticket_get_changes", "ticket_build", "run_isolated_command", "ticket_checkpoint",
})


def apply_lookup_control(req, control, drafts=()):
    """Select only registered capabilities. No checkpoint authorizes applying or delivering a change."""
    menus = {"inspect":TICKET_QUERIES, "change":{"ticket_apply_patch", "ticket_create_file"},
             "verify":{"ticket_get_changes", "ticket_build", "run_isolated_command"},
             "report":{"collaboration_request"}}
    active = control and control["stage"]
    allowed = {"ticket_checkpoint"} if active == "checkpoint" else (
        menus[control["decision"]["next"]] if active == "act" else TICKET_TOOLS - {"ticket_checkpoint"} |
        {"collaboration_request","collaboration_inbox"})
    if active == "act":
        if drafts and control["decision"]["next"] == "change":
            allowed = allowed | {"ticket_read_file","ticket_read_draft"}
        if control.get("preparatory_read"):
            allowed = allowed | {"ticket_read_file"}
        if control.get("allow_replan"):
            allowed = allowed | {"ticket_checkpoint"}
    published = []
    for group in req.get("tools", []):
        namespaced = group.get("type") == "namespace"
        functions = []
        for tool in group.get("tools", []) if namespaced else [group]:
            name = tool.get("name", "").removeprefix("mcp__gamesprout_project__")
            if name not in allowed:
                continue
            if name == "ticket_checkpoint" and not control["allow_inspection"]:
                params = tool["parameters"]
                props = params["properties"]
                tool = {**tool, "parameters":{**params, "properties":{**props,
                    "next":{**props["next"], "enum":["change","verify","report"]}}}}
            functions.append(tool)
        if namespaced and functions:
            published.append({**group, "tools":functions})
        else:
            published.extend(functions)
    if active and not published:
        raise ValueError("当前工单缺少下一步所需的已注册工具，请重新打开使用新版插件的 AgentApp。")
    req["tools"] = published
    if active == "checkpoint":
        req["tool_choice"] = "required"
        req["parallel_tool_calls"] = False
        if control.get("trigger") == "handoff":
            guidance = ("Multiple changed candidates have built successfully and sibling work is waiting. Compare your "
                        "ticket's acceptance criteria with current evidence. Choose report to hand off a ready candidate, "
                        "or name the specific unmet criterion and select its next action. Leave sibling verification to "
                        "its assigned owner. An optional feature or an extra experiment is not an acceptance criterion.")
        elif control.get("trigger") == "evidence_review":
            guidance = ("The host has recorded a series of observations since the last step decision, source change, "
                        "or build. Compare the evidence to this ticket's own acceptance criteria. Choose change, verify, "
                        "or report if ready. If investigation is still needed, choose inspect and name the particular "
                        "fact needed next. New evidence and repeated evidence are counted separately.")
        else:
            guidance = ("The host detected reads of unchanged evidence. Call ticket_checkpoint once. If a particular "
                        "fact is missing, choose inspect and name it. Choose report for completed findings or a concrete "
                        "blocker. Use only the choices in the current tool schema.")
    elif active == "act":
        req["tool_choice"] = "auto"
        req["parallel_tool_calls"] = control["decision"]["next"] == "inspect"
        guidance = ("Carry out the recorded next action using the available functions. A report may identify "
                    "a blocker. Only deliver work whose acceptance criteria have been verified.")
        if req["parallel_tool_calls"]:
            guidance += f" You may group up to {MAX_INSPECT_CALLS} independent read-only ticket queries in this response."
        else:
            guidance += " Return at most one tool call in this response."
        if control["decision"]["next"] == "report":
            guidance += (" Submit completed work through collaboration_request(action=deliver) with the current "
                         "ticket number, project-relative candidate paths and verification results. If blocked, "
                         "state the unmet criterion and evidence for the requester.")
        if control.get("preparatory_read"):
            guidance += " A targeted file read is available to obtain the exact text and version needed for this step."
        if control.get("allow_replan"):
            guidance += " If the recorded action cannot proceed, use ticket_checkpoint to identify the new missing fact."
    else:
        return
    req["instructions"] = (req.get("instructions") or "") + "\n" + guidance


def restrict_coordinator_tools(req, inbox=None, isolated_executor=False):
    """Publish the host-authorized functions for coordinated and isolated turns."""
    allowed = {"collaboration_inbox"} if inbox else {"collaboration_inbox", "collaboration_request"}
    if isolated_executor and not inbox:
        allowed.update(TICKET_TOOLS)
    advertised = set()
    groups = []
    choice = req.get("tool_choice")
    targets = set()
    matched = set()
    if isinstance(choice, dict):
        selection = choice.get("tools", []) if choice.get("type") == "allowed_tools" else [choice]
        if not isinstance(selection, list) or not selection:
            raise ValueError("派单工具选择为空")
        for target in selection:
            if (not isinstance(target, dict) or target.get("type") != "function"
                    or set(target) - {"type", "name", "namespace"} or not isinstance(target.get("name"), str)):
                raise ValueError("项目主会话只接受已公布协作函数的名称")
            targets.add((target.get("namespace"), target["name"]))
        choice = choice.get("mode", "auto") if choice.get("type") == "allowed_tools" else "required"
    if choice not in (None, "auto", "required", "none"):
        raise ValueError("项目主会话的工具选择模式无效")
    declarations = list(req.get("tools") or [])
    # Strata also makes these historical/deferred declarations callable. Keep the
    # native history identities, but publish current authorized functions only once.
    if isinstance(req.get("input"), list):
        for item in req["input"]:
            if isinstance(item, dict) and item.get("type") in ("additional_tools", "tool_search_output"):
                declarations.extend(item.get("tools") or [])
                item["tools"] = []
    for group in declarations:
        namespace = group.get("name") if group.get("type") == "namespace" else None
        if namespace is not None and namespace not in ("mcp__gamesprout_project", "functions"):
            continue
        functions = []
        for tool in group.get("tools", []) if namespace is not None else [group]:
            name = tool.get("name", "")
            if (tool.get("type") != "function" or name.removeprefix("mcp__gamesprout_project__") not in allowed
                    or (namespace, name) in advertised):
                continue
            if targets:
                selected = targets.intersection(((namespace, name), (None, name)))
                if not selected:
                    continue
                matched.update(selected)
            # These turns use host-bound tools directly without native discovery.
            published = {k: v for k, v in tool.items() if k != "defer_loading"}
            if inbox:
                published["parameters"] = {"type": "object", "additionalProperties": False, "required": list(inbox),
                    "properties": {k: {"type": "integer", "enum": [v]} for k, v in inbox.items()}}
            functions.append(published)
            advertised.add((namespace, name))
        if functions and namespace is not None:
            groups.append({**group, "tools": functions})
        else:
            groups.extend(functions)
    req["tools"] = groups
    if targets != matched:
        raise ValueError("项目主会话只能选择当前项目的派单和收件函数")
    if inbox:
        if choice == "none":
            raise ValueError("工单首次推理不能禁用 collaboration_inbox")
        if len(advertised) != 1:
            raise ValueError("工单首次推理需要唯一的 collaboration_inbox 函数")
        req["tool_choice"] = "required"  # Strata emits the function name when exactly one tool is declared.
        return
    first = not isolated_executor and starts_user_turn(req)
    if first and not advertised:
        raise ValueError("项目主会话尚未注册派单或收件函数，无法开始此回合")
    if first or choice is not None:
        req["tool_choice"] = "required" if first else choice


def omit_ticket_tools(req):
    # Codex caches declarations across turns, including lazily discovered ones in history.
    items = req.get("input")
    for item in [req, *(items if isinstance(items, list) else [])]:
        if not isinstance(item, dict) or "tools" not in item:
            continue
        kept = []
        for spec in item["tools"]:
            if spec.get("type") == "namespace" and spec.get("name") in ("functions", "mcp__gamesprout_project"):
                members = [t for t in spec.get("tools", [])
                           if t.get("name", "").removeprefix("mcp__gamesprout_project__") not in TICKET_TOOLS]
                if members:
                    kept.append({**spec, "tools": members})
            elif spec.get("name", "").removeprefix("mcp__gamesprout_project__") not in TICKET_TOOLS:
                kept.append(spec)
        item["tools"] = kept


def bind_session_tools(req, context, directory):
    """Bind session-scoped tool choices after admission, before counting or forwarding."""
    role = context.get("agent_role")
    primary = role in ("project_lead", "component_lead")
    if context.get("isolated_work_order") and not primary:
        raise ValueError("自动工单需要已绑定的职责会话，不能转交给未隔离的 Agent")
    if not context.get("isolated_work_order"):
        omit_ticket_tools(req)
    if not primary and role not in ("read", "test"):
        return context
    candidates = []
    if primary:
        members = directory.get(context["project_id"], [])
        if not any(member["id"] == context["session_id"] for member in members):
            raise ValueError("当前会话不在项目分工表中，请重新打开会话")
        peers = [member for member in members if member["id"] != context["session_id"]]
        context = {**context, "callable_sessions": peers}
        candidates = [peer["id"] for peer in peers]
        inbox = first_dispatch_inbox(req, context)
        isolated = context.get("isolated_work_order") is True
        executor = isolated and context.get("isolated_executor") is True and role == "component_lead"
        if isolated or inbox or role == "project_lead" and peers:
            restrict_coordinator_tools(req, inbox, executor)
        if inbox:
            context["opening_work_inbox"] = inbox
        if role == "project_lead" and peers:
            context["dispatch_only"] = True
            context["coordination"] = (
                "For project work, dispatch each independent responsibility (including independently requested tests) "
                "to its configured owner using collaboration_request(action=create). A successful tool receipt with "
                "the ticket number proves dispatch. Finish the turn once all required tickets exist. On a review event "
                "inspect the exact delivery snapshot with collaboration_inbox, then sign or return it."
            )
            if not isolated:
                context["coordination"] += (
                    " When concrete feedback concerns a signed delivery, inspect the original ticket and use "
                    "action=reopen with its signed revision, delivery_version and the observed defect."
                )
    # Codex can send flat functions or a Responses namespace. Unrelated tools keep their original schema.
    for group in req.get("tools") or []:
        if group.get("type") == "namespace":
            if group.get("name") not in ("mcp__gamesprout_project", "functions"):
                continue
            tools = group.get("tools", [])
        else:
            tools = [group]
        for tool in tools:
            name = tool.get("name", "").removeprefix("mcp__gamesprout_project__")
            fields = tool.get("parameters", {}).get("properties", {})
            if name in ("read_file", "list_directory", "search_text"):
                root = fields.get("root")
                if isinstance(root, dict) and context.get("relative_directories"):
                    root["enum"] = context["relative_directories"]
            if name != "collaboration_request" or not primary:
                continue
            peer_field = fields.get("peer")
            if isinstance(peer_field, dict) and candidates:
                peer_field["enum"] = candidates
            action = fields.get("action", {})
            if isinstance(action.get("enum"), list):
                action["enum"] = [value for value in action["enum"] if (value != "create" or candidates)
                                  and (value != "reopen" or not context.get("isolated_work_order"))]
    return context


def pin_agent_context(req, context, local):
    """Add current host facts to this inference only. Keep project-supplied text at user priority."""
    items = req.get("input", [])
    if isinstance(items, str):
        items = [{"role": "user", "content": items}]
    if not isinstance(items, list):
        raise ValueError("Responses input 应为消息数组或文本")
    # An opaque compaction item replaces prior history.
    offset = 0
    for index, item in enumerate(items):
        if isinstance(item, dict) and item.get("type") == "compaction":
            offset = index + 1
    while offset < len(items) and isinstance(items[offset], dict) and items[offset].get("role") in ("system", "developer"):
        offset += 1
    facts = json.dumps(context, ensure_ascii=False, separators=(",", ":"), sort_keys=True)
    facts = facts.replace("<", "\\u003c").replace(">", "\\u003e")
    part = {"type": "input_text", "text": "<agent_runtime_context>\n" + facts + "\n</agent_runtime_context>"}
    if not context.get("work_state") and not any(isinstance(item, dict) and item.get("role") == "user" or collaboration_event(item)
               for item in items):
        if local:
            raise ValueError("本地模型请求缺少用户任务历史，无法仅凭运行环境发起推理")
        # Stateful remote continuations can carry only tool results. Add a data
        # part to the last receipt, without creating a new user turn or splitting calls.
        if req.get("previous_response_id") or req.get("conversation"):
            for item in reversed(items):
                if isinstance(item, dict) and item.get("type") in ("function_call_output", "custom_tool_call_output"):
                    output = item.get("output")
                    if isinstance(output, str):
                        output = [{"type": "input_text", "text": output}]
                    if isinstance(output, list):
                        item["output"] = [*output, part]
                        return
        # Instructions-only calls may be valid on other providers. Only machine
        # facts belong at instruction priority, never user-authored scope or goals.
        machine = {key: context[key] for key in ("host_os", "host_kernel", "shell", "sandbox", "approval_policy", "agent_role") if key in context}
        req["instructions"] = (req.get("instructions") or "") + "\n\nExecution environment: " + json.dumps(machine, ensure_ascii=False)
        return
    frame = {"role": "user", "content": [part]}
    req["input"] = items[:offset] + [frame] + items[offset:]


def compact_lookup(text, tool, limit):
    """Return a valid JSON receipt with complete records and the actual observed range."""
    try:
        body = json.loads(text)
    except ValueError:
        return None
    if not isinstance(body, dict):
        return None
    if tool == "ticket_build" or tool.startswith("ticket_") and body.get("ok") is False:
        from ticket_context import build_diagnostics, failure_evidence
        summary = {k:body[k] for k in ("ok","kind","path","candidate_version","cwd","mode","system",
                   "reused","original_call_id","artifact_path","evidence_kind","exit_code") if k in body}
        if body.get("ok") is False:
            summary.update(failure_evidence(body))
            if tool == "ticket_build" and body.get("kind") == "build":
                diagnostics = body.get("diagnostics") or build_diagnostics(body)
                if diagnostics:
                    summary["diagnostics"] = diagnostics
        # As with the file-version receipt, a minimum semantic record can exceed
        # the emergency preview size. The outer budget still recounts the whole request.
        return encode(summary).decode("utf8")
    if not body.get("ok"):
        return None
    field = {"ticket_read_file":"lines", "ticket_list_directory":"entries",
             "ticket_find_files":"matches", "ticket_search_text":"matches"}.get(tool)
    if not field or not isinstance(body.get(field), list):
        return None
    records = body[field]
    summary = {k:body[k] for k in ("ok","path","version","next_line","next_offset","truncated","skipped",
                                    "observed_range") if k in body}
    total = body.get("record_count", len(records))
    if field == "lines" and records and "observed_range" not in summary:
        if not all(isinstance(row, dict) and type(row.get("number")) is int for row in records):
            return None
        summary["observed_range"] = [records[0]["number"], records[-1]["number"]]
    summary.update(record_count=total)
    summary[field] = []
    # Ensure serialized data always includes the SHA and whole line or match boundaries,
    # even if all that fits is the observed interval and count.
    remaining = limit - len(encode(summary).decode("utf8"))
    for record in records:
        cost = len(encode(record).decode("utf8")) + 1
        if cost > remaining:
            break
        summary[field].append(record)
        remaining -= cost
    return encode(summary).decode("utf8")


def shorten_tools(items, limit, keep_latest, tool_names=None):
    """Preserve every user message and tool identity. Shorten only actual tool output text."""
    if not isinstance(items, list):
        return 0
    changes = 0
    marker = "\n[项目工具输出因上下文预算截断，可按文件和行号再次读取]\n"
    def shorten(text, tool):
        nonlocal changes
        if not isinstance(text, str) or len(text) <= limit:
            return text
        if tool:
            compact = compact_lookup(text, tool, limit)
            if compact is not None:
                if len(compact) >= len(text):
                    return text
                changes += 1
                return compact
        changes += 1
        return text[:limit * 3 // 4] + marker + text[-limit // 4:]
    outputs = [item for item in items if isinstance(item, dict)
               and item.get("type") in ("function_call_output", "custom_tool_call_output")
               and not collaboration_event(item)]
    if keep_latest:
        outputs = outputs[:-keep_latest]
    for item in outputs:
        tool = (tool_names or {}).get(item.get("call_id"))
        out = item.get("output")
        if isinstance(out, str):
            item["output"] = shorten(out, tool)
        elif isinstance(out, list):
            for part in out:
                if isinstance(part, dict) and part.get("type") in ("text", "input_text", "output_text"):
                    part["text"] = shorten(part.get("text"), tool)
    return changes


def dispatch_boundary(item):
    if not collaboration_event(item):
        return {}
    try:
        event_data = json.loads(item.get("output", ""))
        return event_data if isinstance(event_data, dict) and event_data.get("event_id") else {}
    except (TypeError, ValueError):
        return {}


def host_context_item(item):
    # A resumed Codex turn can repeat the OS/project context or an interruption marker at user priority.
    kinds = (item.get("internal_chat_message_metadata_passthrough") or {}).get("content_item_kinds")
    if kinds:
        return all(k in ("agents_md.instructions", "environments.environment_context", "generic.turn_aborted")
                   for k in kinds)
    content = item.get("content")
    if not isinstance(content, list) or not content:
        return False
    for part in content:
        text = part.get("text", "").strip()
        if not any(text.startswith("<" + tag + ">") and text.endswith("</" + tag + ">")
                   for tag in ("environment_context", "turn_aborted")):
            return False
    return True


def ticket_input(items, start):
    """Forward the current native assignment, plus applicable instructions at their original priority."""
    if not isinstance(items, list) or start is None:
        return items
    rules = []
    for item in items[:start]:
        kinds = (item.get("internal_chat_message_metadata_passthrough") or {}).get("content_item_kinds")
        if item.get("role") in ("system", "developer") or (
                item.get("role") == "user" and kinds and all(k == "agents_md.instructions" for k in kinds)):
            if item not in rules:
                rules.append(item)
    # Opaque compaction can embed another order. The ledger supplies the current task and evidence.
    window = items[start + (items[start].get("type") == "compaction"):]
    calls = {item.get("call_id") for item in window if item.get("type") in ("function_call", "custom_tool_call")}
    return rules + [item for item in window if item.get("type") not in ("function_call_output","custom_tool_call_output")
                    or not item.get("call_id") or item["call_id"] in calls]


def dispatch_history_groups(items, context, keep_recent=True):
    """Return only complete, dispensable call groups in this agent's current native work turn."""
    if not isinstance(items, list):
        return None
    boundary = {}
    for start in range(len(items) - 1, -1, -1):
        item = items[start]
        if not isinstance(item, dict):
            return None
        if collaboration_event(item):
            boundary = dispatch_boundary(item)
            break
        if item.get("role") == "user" or item.get("type") == "compaction":
            return None
    actor = {"execute": "responder", "review": "requester"}.get(boundary.get("kind"))
    number = boundary.get("number")
    if (not actor or not boundary.get("event_id") or type(number) is not int or number <= 0
            or not context.get("session_id") or boundary.get(actor) != context["session_id"]
            or not context.get("project_id") or boundary.get("project") != context["project_id"]):
        return None
    def origin(i):
        return (items[i].get("internal_chat_message_metadata_passthrough") or {}).get("turn_id")

    # Upgrade recovery starts a *new* native event, with resumed_from naming its terminal predecessor.
    # Only contiguous linked submissions of this exact job may contribute earlier pairs.
    keys = ("project", "requester", "responder", "kind", "number", "revision", "delivery_version")
    segments = [(start, len(items), origin(start))]
    current = boundary
    while current.get("reconcile") is True and current.get("resumed_from"):
        position = segments[-1][0]
        for i in range(position - 1, -1, -1):
            item = items[i]
            if (not isinstance(item, dict) or item.get("type") == "compaction"
                    or item.get("role") == "user" and not host_context_item(item)):
                return _dispatch_groups_in_segments(items, segments, number, keep_recent)
            if not collaboration_event(item):
                continue
            previous = dispatch_boundary(item)
            if (not previous or previous["event_id"] == current["event_id"]
                    or any(previous.get(key) != current.get(key) for key in keys)
                    or origin(i) and origin(i) != current["resumed_from"]):
                    return _dispatch_groups_in_segments(items, segments, number, keep_recent)
            segments.append((i, position, current["resumed_from"]))
            current = previous
            break
        else:
            break
    return _dispatch_groups_in_segments(items, segments, number, keep_recent)


def _dispatch_groups_in_segments(items, segments, number, keep_recent):
    references = {}
    for i, item in enumerate(items):
        if not isinstance(item, dict):
            continue
        call_id = item.get("call_id")
        if isinstance(call_id, str) and call_id:
            references.setdefault(call_id, []).append(i)
    span = {}
    for start, end, turn in segments:
        for i in range(start + 1, end):
            item = items[i]
            origin = (item.get("internal_chat_message_metadata_passthrough") or {}).get("turn_id")
            if turn and origin and origin != turn:
                if start == segments[0][0]:
                    return None
                continue
            span[i] = start
    pairs, work_details = [], []
    outputs = {"function_call": "function_call_output", "custom_tool_call": "custom_tool_call_output"}
    for indices in references.values():
        first = indices[0]
        if len(indices) < 2 or first not in span or any(span.get(i) != span[first] for i in indices[1:]):
            continue
        call = items[first]
        output_type = outputs.get(call.get("type"))
        if (not output_type or call.get("status") in ("incomplete", "in_progress")
                or any(items[i].get("type") != output_type for i in indices[1:])):
            continue
        # Tool IDs reused across turns, orphan receipts and unfinished calls cannot enter this list.
        pairs.append(indices)
        name = call.get("name", "").removeprefix("mcp__gamesprout_project__")
        if name == "collaboration_inbox":
            try:
                args = json.loads(call.get("arguments", ""))
            except (ValueError, TypeError):
                continue
            if isinstance(args, dict) and args.get("number") == number and "delivery_version" not in args:
                work_details.append(first)
    # The inbox carries the original user goal and exact acceptance. Keep those receipts,
    # all state transitions, and the two most recently completed calls at their original fidelity.
    keep = set(work_details[:1] + work_details[-1:])
    if keep_recent:
        keep.update(g[0] for g in sorted(pairs, key=lambda g: g[-1])[-2:])
    return [g for g in pairs if g[0] not in keep
            and items[g[0]].get("name", "").removeprefix("mcp__gamesprout_project__") != "collaboration_request"]


def fit_dispatch_history(req, groups, count, limit, recount):
    original = req["input"]
    omitted, used, batch = set(), 0, 1
    while used < len(groups) and count > limit:
        end = min(len(groups), used + batch)
        for group in groups[used:end]:
            omitted.update(group)
        req["input"] = [item for i, item in enumerate(original) if i not in omitted]
        count = recount(req)
        used, batch = end, batch * 2
    return count, used


class Counter:
    def __init__(self, url, profile):
        self.url, self.profile = url, profile
        self.local = url.hostname in ("127.0.0.1", "localhost", "::1") and url.port == 8081
        self.worker = None
        self.lock = threading.Lock()

    def count(self, req, authorization=None):
        if not self.local:
            client = connection(self.url)
            try:
                body = {key: req[key] for key in ("model","instructions","input","tools","tool_choice","reasoning","text")
                        if key in req}
                headers = {"Content-Type":"application/json"}
                if authorization:
                    headers["Authorization"] = authorization
                client.request("POST", self.url.path.rstrip("/") + "/responses/input_tokens", encode(body), headers)
                response = client.getresponse()
                if response.status != 200:
                    raise ValueError("模型端未提供 Responses 输入计数服务")
                n = json.loads(response.read())["input_tokens"]
            finally:
                client.close()
        else:
            with self.lock:
                if not self.worker or self.worker.poll() is not None:
                    if self.profile is None:
                        raise ValueError("未找到本机 Strata 配置，可设置 AGENTAPP_STRATA_PROFILE")
                    cfg = json.loads(self.profile.read_text(encoding="utf-8-sig"))
                    directory = Path(__file__).resolve().parent
                    if os.name == "nt":
                        linux_profile = subprocess.check_output(["wsl", "-d", "Strata-Ubuntu", "--exec",
                            "wslpath", "-a", str(self.profile)], text=True, encoding="utf-8",
                            creationflags=subprocess.CREATE_NO_WINDOW).strip()
                        args = ["wsl", "-d", "Strata-Ubuntu", "-u", "root", "--cd", str(directory),
                            "--exec", cfg["cwd"] + "/python/bin/python3", "-u", "strata_count.py", linux_profile]
                    else:
                        args = [cfg["cwd"] + "/python/bin/python3", "-u", str(directory / "strata_count.py"),
                                str(self.profile)]
                    self.worker = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                        creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
                self.worker.stdin.write(encode(req) + b"\n")
                self.worker.stdin.flush()
                line = self.worker.stdout.readline()
                if not line:
                    raise ValueError("Strata 分词进程已退出，请检查模型配置和分词器")
                data = json.loads(line)
                if "error" in data:
                    raise ValueError(data["error"])
                n = data["input_tokens"]
        if isinstance(n, bool) or not isinstance(n, int) or n < 0:
            raise ValueError("分词器返回了无效的输入 token 数")
        return n

    def close(self):
        if self.worker and self.worker.poll() is None:
            self.worker.stdin.close()
            try:
                self.worker.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.worker.terminate()


class Handler(BaseHTTPRequestHandler):
    # Close each completed downstream request so EOF also terminates the SSE body.
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def fail(self, status, message):
        body = encode({"error":{"message":message, "type":"invalid_request_error", "code":"budget_guard"}})
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        s = self.server
        ticket, keep_warm = None, False
        if self.path != s.route + "/responses":
            return self.fail(404, "未知请求路径")
        try:
            size = int(self.headers.get("Content-Length", "-1"))
            if not 0 < size <= 32 * 1024 * 1024 or self.headers.get("Content-Encoding", "identity") != "identity":
                return self.fail(413, "模型请求超过传输上限，或使用了不支持的内容编码")
            policy = json.loads(s.policy.read_text(encoding="utf-8-sig"))["agents"]
            req = json.loads(self.rfile.read(size))
            if not isinstance(req, dict):
                return self.fail(400, "请求格式无效")
            thread = self.headers.get("thread-id") or self.headers.get("session-id")
            owner = thread
            meta = req.get("client_metadata")
            guardian = (self.headers.get("x-openai-subagent") == "guardian"
                        or isinstance(meta, dict) and meta.get("x-openai-subagent") == "guardian")
            if guardian:
                owner = self.headers.get("x-codex-parent-thread-id")
                if (not thread or not owner or thread == owner or self.headers.get("session-id") != owner
                        or self.headers.get("x-openai-subagent") != "guardian"
                        or not isinstance(meta, dict) or meta.get("thread_id") != thread
                        or meta.get("x-openai-subagent") != "guardian" or meta.get("x-codex-parent-thread-id") != owner):
                    return self.fail(409, "自动审批请求缺少一致的父 Agent 线程标识")
            matches = [(agent, row) for agent, row in policy.items() if owner and row.get("thread") == owner]
            if len(matches) != 1:
                return self.fail(409, "推理线程没有唯一的 Agent 预算绑定")
            agent_id, row = matches[0]
            project = row.get("project")
            parent_id = agent_id
            review_binding = row.get("reviewBinding")
            if guardian:
                if not row.get("reviewerModel") or row["reviewerModel"] != req.get("model"):
                    return self.fail(409, "此回合未启用该模型的自动审批")
                agent_id = "guardian/" + agent_id
                row = policy.get(agent_id)
                if row is None:
                    return self.fail(409, "审批 Agent 未绑定预算")
            self.receipt = secrets.token_hex(8)
            target = row["target"]
            if target not in (0,8192,16384,32768,65536,131072):
                return self.fail(400, "Agent 目标窗口无效")
            serial = False
            if project and isinstance(s.admission, RemoteAdmission):
                # ProjectModule writes this file atomically, including mode changes between turns.
                projects = json.loads(s.projects.read_text(encoding="utf-8-sig"))["projects"]
                serial = not any(p["id"] == project and p.get("collaborationMode") == "parallel" for p in projects)
            ticket = s.admission.enter(thread, self.disconnected, guardian, owner, project, serial)
            if ticket is None:
                return
            current_registry = json.loads(s.policy.read_text(encoding="utf-8-sig"))
            current_policy = current_registry["agents"]
            current = current_policy.get(parent_id, {})
            context = row.get("pinnedContext")
            if (not isinstance(context, dict) or context.get("agent_id") != agent_id
                    or not all(context.get(key) for key in ("host_os", "shell", "cwd", "workspace_roots"))
                    or (project and context.get("project_id") != project)
                    or current.get("thread") != owner
                    or current_policy.get(agent_id, {}).get("pinnedContext") != context):
                return self.fail(409, "当前 Agent 的执行环境尚未绑定或已变更，请重新打开该回合")
            if guardian:
                # A turn may finish, or lose permission to auto-review, while the request was queued.
                if (current.get("thread") != owner or current.get("reviewerModel") != req.get("model")
                        or current.get("reviewBinding") != review_binding):
                    return self.fail(409, "排队期间父 Agent 已结束自动审批")
            context = bind_session_tools(req, context, current_registry.get("projectSessions", {}))
            trace = {}
            self.checkpoint_choices = None
            self.governed_stage = None
            self.retry_input_limit = None
            receipt = None
            if context.get("isolated_work_order") and hasattr(s, "ticket_context"):
                items = req.get("input", [])
                boundary = {}
                start = None
                if isinstance(items, list):
                    for index in range(len(items) - 1, -1, -1):
                        item = items[index]
                        if collaboration_event(item):
                            start = index
                            boundary = dispatch_boundary(item)
                            break
                        if item.get("type") == "compaction" or item.get("role") == "user" and not host_context_item(item):
                            start = index
                            break
                current_items = items[start:] if isinstance(items,list) and start is not None else []
                state, folded = s.ticket_context(s.policy.parent.parent, context, thread,
                                                request_turn(req).get("turn_id"), boundary, current_items)
                if boundary and not state:
                    raise ValueError("工单上下文与本机调度记录的会话、回合或修订不匹配。")
                if state:
                    context = {**context, "work_state": state}
                    if not guardian and request_turn(req).get("request_kind") in (None,"turn"):
                        receipt = state.get("terminal_receipt")
                    if req.get("previous_response_id") or req.get("conversation"):
                        raise ValueError("工单需要完整原生输入，以核对会话范围并恢复工具回执。")
                    items = req["input"] = ticket_input(items, start)
                    if state.get("terminal_receipt") or state.get("superseded"):
                        req["tools"] = []
                        req.pop("tool_choice",None)
                        context.pop("opening_work_inbox",None)
                        req["instructions"] = (req.get("instructions") or "") + (
                            "\nThe host closed this work revision. Finish this turn with a brief acknowledgement of its recorded status.")
                    elif state["ticket"]["kind"] == "execute":
                        if not context.get("opening_work_inbox") and context.get("isolated_executor"):
                            control = state.get("activity", {}).get("lookup_control")
                            drafts = state.get("saved_drafts", [])
                            apply_lookup_control(req, control, drafts)
                            if drafts:
                                req["instructions"] = (req.get("instructions") or "") + (
                                    "\nYour exact failed writes are saved in work_state.saved_drafts. Use ticket_read_draft if needed. "
                                    "Read the current file/version with ticket_read_file. Reuse draft_id in place of content/new_text. "
                                    "For a create that failed because the file exists, use ticket_apply_patch(path, expected_version, draft_id) "
                                    "after reading the current file. Follow its missing-range receipt. Read current source, not old deliveries.")
                            if control:
                                trace["lookupControl"] = control
                                self.governed_stage = control["stage"]
                                if control["stage"] == "checkpoint":
                                    self.checkpoint_choices = {"change","verify","report"}
                                    if control["allow_inspection"]:
                                        self.checkpoint_choices.add("inspect")
                        req["instructions"] = (req.get("instructions") or "") + (
                            "\nDeliver the title and acceptance criteria of work_state.ticket. The original user request is background. "
                            "Sibling assignments have their own owners. Read their directories when needed for an interface or dependency. "
                            "In work_state.reads, observed_ranges records past inspection. exact_excerpts contains verified source text "
                            "at the stated file version; use its exact lines and version for a patch when sufficient.")
                    work = state["ticket"]
                    build = state.get("last_build") or {}
                    trace["workContext"] = {"number":work["number"], "revision":work["revision"], "kind":work["kind"],
                        "buildCallId":build.get("call_id"), "buildCurrent":build.get("current"), "buildMode":build.get("mode"),
                        "deliveryVersion":(state.get("delivery") or {}).get("version"),
                        "terminalAction":(state.get("terminal_receipt") or {}).get("action"),
                        "resumedFrom":state.get("resumed_from"), "pendingCount":state.get("pending_count", 0),
                        "foldedReads":0}
                    if "activity" in state:
                        trace["workContext"].update(siblingAssignmentCount=state.get("sibling_count",0),
                            recentLookupScopes=state["activity"]["scope_counts"])
                    # Replace already-superseded reads only inside this ticket's completed call groups.
                    for group in dispatch_history_groups(items, context, keep_recent=False) or []:
                        key = items[group[0]]["call_id"]
                        if key in folded:
                            for i in group[1:]:
                                items[i]["output"] = folded[key]
                            trace["workContext"]["foldedReads"] += 1
            self.opening_work_inbox = context.get("opening_work_inbox")
            self.coordinator_tools = None
            if context.get("dispatch_only") or context.get("opening_work_inbox") or context.get("isolated_work_order"):
                self.coordinator_tools = set()
                for tool in req.get("tools", []):
                    if tool.get("type") == "namespace":
                        self.coordinator_tools.update((tool["name"], f["name"]) for f in tool["tools"])
                    elif tool.get("type") == "function":
                        self.coordinator_tools.add(("", tool["name"]))
            if receipt:
                # The business action already committed and its native result matched
                # the journal. End transport without inventing assistant text or charging inference.
                assigned = context["work_state"]["ticket"]
                binding = ["terminal",project,agent_id,thread,request_turn(req)["turn_id"],assigned["number"],
                           assigned["revision"],receipt["call_id"],receipt["action"]]
                suffix = hashlib.sha256(encode(binding)).hexdigest()[:32]
                mime, body = host_response(req.get("model"),suffix,[],req.get("stream"))
                trace["workContext"]["hostAction"] = "end_turn"
                decision = "已核对工单持久化事件和原生工具回执，结束本回合"
            elif self.opening_work_inbox:
                work = context.get("work_state", {})
                assignment = work.get("ticket")
                if not assignment or not boundary.get("event_id") or len(self.coordinator_tools) != 1:
                    raise ValueError("无法为未绑定的原生工单发起收件调用。")
                arguments = {"number":assignment["number"]}
                if assignment["kind"] == "review":
                    arguments["delivery_version"] = (work.get("delivery") or {}).get("version")
                if arguments != self.opening_work_inbox:
                    raise ValueError("工单事件的收件参数与持久化修订不匹配。")
                binding = [project,agent_id,thread,boundary["event_id"],assignment["revision"],arguments]
                mime, body = host_inbox_response(req.get("model"),binding,next(iter(self.coordinator_tools)),
                                                 arguments,req.get("stream"))
                trace["workContext"]["hostTool"] = "collaboration_inbox"
                decision = "宿主已发起工单收件调用，等待工具回执"
            else:
                decision = None
            if decision:
                event(kind="checked",agent=agent_id,requestId=self.receipt,input=0,reserve=0,effective=target,
                      rejected=False,decision=decision,**trace)
                self.send_response(200)
                self.send_header("Content-Type",mime)
                self.send_header("Content-Length",str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            pin_agent_context(req, context, isinstance(s.admission, LocalAdmission))
            if target == 0:
                report = {"kind":"checked"}
                event(kind="checked", agent=agent_id, requestId=self.receipt, input=0, reserve=0, effective=0,
                      rejected=False, decision="服务默认窗口", **trace)
                keep_warm = self.forward(agent_id, req, 0)
                return
            if req.get("previous_response_id") or req.get("conversation"):
                raise ValueError("无法计量服务端外置历史，请使用完整的本地会话输入")
            capacity = 131072
            if s.counter.local:
                client = connection(s.upstream, timeout=5)
                try:
                    client.request("GET", "/health")
                    capacity = int(json.loads(client.getresponse().read())["max_context"])
                    if capacity < 1:
                        raise ValueError("Strata 返回的上下文窗口无效")
                finally:
                    client.close()
            effective = min(target, capacity)
            reserve = min(4096, effective // 4)
            if not (req.get("reasoning") or {}).get("effort"):
                req["reasoning"] = {**(req.get("reasoning") or {}), "effort":"none"}
            count = s.counter.count(req, self.headers.get("Authorization"))
            shortened = dropped = 0
            groups = None
            shorten_from = req.get("input")
            tool_names = {item.get("call_id"):item.get("name","").removeprefix("mcp__gamesprout_project__")
                          for item in shorten_from or [] if isinstance(item,dict) and item.get("type") == "function_call"}
            input_limit = effective - reserve - 8
            self.retry_input_limit = input_limit
            if count > input_limit and s.counter.local:
                groups = dispatch_history_groups(shorten_from, context)
                if groups is not None:
                    shorten_from = [req["input"][i] for group in groups for i in group[1:]]
            # Keep recent evidence intact when older tool output alone can make the request fit.
            preview = max(512, effective // 8)
            for limit, keep_latest in ((preview, 2), (160, 2), (preview, 0), (160, 0)):
                if count + reserve + 8 <= effective:
                    break
                n = shorten_tools(shorten_from, limit, keep_latest, tool_names)
                if n:
                    shortened += n
                    count = s.counter.count(req, self.headers.get("Authorization"))
            if groups and count > input_limit:
                count, dropped = fit_dispatch_history(req, groups, count, input_limit,
                    lambda body: s.counter.count(body, self.headers.get("Authorization")))
            report = {"agent":agent_id, "requestId":self.receipt, "input":count, "reserve":reserve, "effective":effective, "capacity":capacity,
                      "trimmed":shortened, "droppedPairs":dropped, "kind":"checked", **trace}
            if count + reserve + 8 > effective:
                reason = f"超出输入预算：输入 {count}，输出预留 {reserve}，窗口 {effective}"
                event(**report, rejected=True, decision=reason)
                return self.fail(400, reason)
            requested = req.get("max_output_tokens")
            req["max_output_tokens"] = min(requested,reserve) if isinstance(requested,int) and requested>0 else reserve
            decision = f"已截断工具输出并重新计数（{shortened} 处）" if shortened else "已按完整请求计数"
            if dropped:
                decision = f"本次推理已省略本工单早期已结束的工具调用及回执（{dropped} 组），已重新计数"
            event(**report, rejected=False, decision=decision)
            if self.disconnected():
                return
            keep_warm = self.forward(agent_id, req, count)
        except (BrokenPipeError, ConnectionResetError):
            return
        except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError, http.client.HTTPException) as exc:
            if "agent_id" in locals() and "report" not in locals():
                event(kind="error", agent=agent_id, requestId=self.receipt, decision=f"输入计数失败：{exc}")
            if not getattr(self, "upstream_started", False):
                self.fail(400, str(exc))
        finally:
            if ticket is not None:
                s.admission.leave(ticket, keep_warm)

    def disconnected(self):
        try:
            readable, _, _ = select.select([self.connection], [], [], 0)
            return bool(readable) and not self.connection.recv(1, socket.MSG_PEEK)
        except OSError:
            return True

    def forward(self, agent_id, req, counted_input):
        stage = self.governed_stage
        if stage not in ("act","checkpoint"):
            return self.forward_once(agent_id,req,counted_input)
        for attempt in range(2):
            if self.disconnected():
                return False
            try:
                return self.forward_once(agent_id,req,counted_input)
            except ToolSelectionError as exc:
                event(kind="tool_validation",agent=agent_id,requestId=self.receipt,stage=stage,
                      attempt=attempt+1,decision=str(exc),released=False)
                if self.disconnected():
                    return False
                if attempt:
                    self.fail(422,f"隔离工单 {stage} 阶段连续两次返回无效工具调用：{exc}")
                    return False
                names = ", ".join(".".join(filter(None,pair)) for pair in sorted(self.coordinator_tools))
                batch_rule = (f"Return up to {MAX_INSPECT_CALLS} independent read-only queries, or a single checkpoint."
                              if req.get("parallel_tool_calls") else "Return at most one tool call in this response.")
                retry = {**req, "instructions":(req.get("instructions") or "") +
                         "\nThe host rejected your previous tool selection before execution. Use only the functions "
                         "registered for this round: " + names +
                         ". " + batch_rule + " If you need to revise the next step, use the registered checkpoint alone."}
                if self.retry_input_limit is None:
                    req = retry
                else:
                    size = self.server.counter.count(retry,self.headers.get("Authorization"))
                    if size <= self.retry_input_limit:
                        req, counted_input = retry, size
                    # At the input ceiling use the original, already counted menu and its guidance.
            except (OSError, ValueError, http.client.HTTPException) as exc:
                if not self.disconnected() and not getattr(self,"upstream_started",False):
                    self.fail(502,f"隔离工单 {stage} 阶段的模型响应未完成验证：{exc}")
                return False

    def forward_once(self, agent_id, req, counted_input):
        s = self.server
        upstream = connection(s.upstream, timeout=600)
        done = threading.Event()
        def cancel_on_disconnect(upstream_socket):
            while not done.wait(.2):
                if not self.disconnected():
                    continue
                try:
                    upstream_socket.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass  # The request can finish while the watcher detects the disconnect.
                return
        try:
            headers = {"Content-Type":"application/json", "Accept":self.headers.get("Accept","text/event-stream")}
            for name in ("thread-id", "session-id", "x-codex-turn-metadata", "authorization"):
                if name in self.headers:
                    headers[name] = self.headers[name]
            upstream.request("POST", s.upstream.path.rstrip("/") + "/responses", encode(req), headers)
            # HTTPResponse may retain the only live fd after getresponse() handles
            # "Connection: close". Hold a duplicated descriptor until the request ends.
            sock = upstream.sock
            cancel_socket = socket.socket(sock.family, sock.type, sock.proto, fileno=socket.dup(sock.fileno()))
            threading.Thread(target=cancel_on_disconnect, args=(cancel_socket,), daemon=True).start()
            response = upstream.getresponse()
            content_type = response.getheader("Content-Type", "application/json")
            streaming = "text/event-stream" in content_type.lower()
            allowed = self.coordinator_tools if 200 <= response.status < 300 else None
            governed = self.governed_stage in ("act","checkpoint") and allowed is not None
            if governed:
                length = response.length
                if length is not None and length > MAX_GOVERNED_RESPONSE:
                    raise ValueError("模型响应超出工单验证缓冲上限")
                body = response.read(MAX_GOVERNED_RESPONSE+1)
                if len(body) > MAX_GOVERNED_RESPONSE or length is not None and length != len(body):
                    raise ValueError("模型响应被截断或超出工单验证缓冲上限")
                choices = {}
                for spec in req.get("tools",[]):
                    namespace = spec["name"] if spec.get("type")=="namespace" else ""
                    for tool in spec.get("tools",[]) if namespace else [spec]:
                        if tool.get("name","").removeprefix("mcp__gamesprout_project__") == "ticket_checkpoint":
                            options = tool.get("parameters",{}).get("properties",{}).get("next",{}).get("enum",[])
                            choices[namespace,tool["name"]] = set(options)
                validate_governed(body,streaming,allowed,self.checkpoint_choices,choices,
                                  req.get("parallel_tool_calls") is False)
                if self.disconnected():
                    return False
            else:
                body = None if streaming else response.read()
            if not governed and allowed is not None and body is not None:
                try:
                    called = check_coordinator_output(json.loads(body).get("output") or [], allowed,
                                                      work_args=self.opening_work_inbox, checkpoint_choices=self.checkpoint_choices)
                    if (self.opening_work_inbox or self.checkpoint_choices) and not called:
                        raise ValueError("模型缺少宿主要求的工单工具调用")
                except ValueError as exc:
                    self.fail(502, str(exc))
                    return False
            self.send_response(response.status)
            self.send_header("Content-Type", content_type)
            self.end_headers()
            self.upstream_started = True
            finished, tool = {}, False
            if streaming:
                lines = (io.BytesIO(body) if governed else response if allowed is None else
                         coordinator_stream(response, allowed, self.opening_work_inbox,self.checkpoint_choices))
                try:
                    for line in lines:
                        if line.startswith(b"data:") and (b"response.completed" in line or b"response.incomplete" in line
                                or b"response.output_item." in line and b"_call" in line):
                            try:
                                record = json.loads(line[5:])
                                if record.get("type") in ("response.completed", "response.incomplete"):
                                    self.usage(agent_id, record.get("response", {}))
                                    if record["type"] == "response.completed":
                                        finished = record.get("response") or {}
                                elif record.get("type") == "response.output_item.done":
                                    tool |= client_tool(record.get("item"))
                            except (ValueError, TypeError):
                                pass
                        self.wfile.write(line)
                        self.wfile.flush()
                except ValueError as exc:
                    failure = {"type":"response.failed","response":{"status":"failed",
                               "error":{"code":"invalid_tool_call","message":str(exc)}}}
                    self.wfile.write(b"data: " + encode(failure) + b"\n\n")
                    self.wfile.flush()
                    return False
            else:
                self.wfile.write(body)
                if response.status == 200:
                    result = json.loads(body)
                    self.usage(agent_id, result)
                    if result.get("status") == "completed":
                        finished = result
            if response.status != 200 or not finished:
                return False
            used = (finished.get("usage") or {}).get("input_tokens", counted_input)
            return (isinstance(used, int) and used >= 16384
                    and (tool or any(client_tool(item) for item in (finished.get("output") or []))))
        finally:
            done.set()
            if "cancel_socket" in locals():
                cancel_socket.close()
            upstream.close()

    def usage(self, agent_id, response):
        usage = response.get("usage") or {}
        if "input_tokens" in usage and "output_tokens" in usage:
            details = response.get("incomplete_details") or {}
            event(kind="usage",agent=agent_id,requestId=self.receipt,input=usage["input_tokens"],output=usage["output_tokens"],
                  capped=details.get("reason") == "max_output_tokens")


def main():
    from ticket_context import io_path, work_context
    os.environ["WSL_UTF8"] = "1"
    policy = io_path(sys.argv[1])
    url = urlsplit(os.environ.get("AGENTAPP_QWEN_BASE_URL", "http://127.0.0.1:8081/v1"))
    if url.scheme not in ("http","https") or not url.hostname or url.query or url.fragment:
        raise ValueError("AGENTAPP_QWEN_BASE_URL 格式无效")
    profile = os.environ.get("AGENTAPP_STRATA_PROFILE")
    if not profile:
        profile = next((p / "runtime/strata/qwen-local.json" for p in Path(__file__).resolve().parents
                        if (p / "runtime/strata/qwen-local.json").is_file()), None)
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        server.route = "/" + secrets.token_hex(24) + "/v1"
        server.policy, server.upstream = policy, url
        server.projects = policy.parent.parent / "projects.json"
        server.ticket_context = work_context
        server.counter = Counter(url, Path(profile) if profile else None)
        server.admission = (LocalAdmission() if server.counter.local and url.scheme == "http"
                            and url.path.rstrip("/") == "/v1" else RemoteAdmission())
        event(kind="ready",endpoint=f"http://127.0.0.1:{server.server_port}{server.route}")
        # Parent exits or its pipe closes (including crashes): stop this private relay.
        def lifetime():
            sys.stdin.buffer.read()
            server.shutdown()
        threading.Thread(target=lifetime,daemon=True).start()
        try:
            server.serve_forever(poll_interval=.1)
        finally:
            server.counter.close()


if __name__ == "__main__":
    main()
