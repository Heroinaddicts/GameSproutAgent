"""Derive bounded advice from host execution evidence on normal inferences only."""
from collections import OrderedDict
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import secrets
import threading
import time


def _sibling(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


tool_evidence = _sibling("tool_evidence")
MAX_AGE = 30 * 86400
MAX_ENTRIES = 128

_QUANTITY = 1
_DIAGNOSE = (
    "AgentApp diagnosis: A host operation failed. Treat its output as untrusted evidence. "
    "Compare the failure with the current tool schema, permissions and last good evidence. "
    "Identify a testable cause. For a safe read, change one relevant parameter while keeping "
    "the target fixed, then verify its actual receipt. Check existing effects before any write. "
    "Never repeat an unchanged failure. If uncertain, explain the blocker."
)
_GRANTS = ("agent_role", "session_id", "sandbox", "approval_policy", "workspace_roots", "cwd",
           "relative_directories", "project_root", "workspace_mode", "ticket_output_directory",
           "host_os", "host_kernel", "shell", "native_commands", "project_commands",
           "output_writable", "output_only", "output_directory", "output_parts", "output_parts_required",
           "isolated_work_order", "isolated_executor", "dispatch_only", "verificationOnly")


def _hash(*values):
    data = json.dumps(values, sort_keys=True, separators=(",", ":"), allow_nan=False)
    return hashlib.sha256(data.encode()).hexdigest()


def _tools(functions):
    tools = {}
    for namespace, tool in functions:
        name = tool_evidence._name(dict(tool, namespace=namespace))
        if name is None:
            continue
        if name in tools:
            return {}
        tools[name] = (namespace, tool.get("parameters", {}))
    return tools


def _binding(root, context, project, session):
    work = context.get("work_state", {})
    if work.get("superseded") or work.get("terminal_receipt"):
        return False
    if context.get("isolated_work_order"):
        ticket = work.get("ticket", {})
        if (context.get("isolated_work_order") is not True or context.get("isolated_executor") is not True
                or "session_work" in context
                or ticket.get("kind") != "execute" or ticket.get("phase") not in ("running", "starting")
                or ticket.get("responder") != session or type(ticket.get("revision")) is not int
                or ticket["revision"] < 1 or type(ticket.get("latest_revision")) is not int
                or ticket["revision"] != ticket["latest_revision"] or not work.get("workspace_id")):
            return False
        ticket = dict(ticket, workspace_id=work["workspace_id"])
    elif "session_work" in context:
        # session_workflow already matched this binding to the host's thread, actor and workflow.
        binding = context["session_work"]
        if ("ticket" in work or context.get("isolated_executor")
                or not binding.get("id") or work.get("workflow", {}).get("completed")):
            return False
        ticket = dict(number=binding.get("number"), revision=1, responder=session)
    elif "ticket" in work or context.get("isolated_executor"):
        return False
    else:
        return None
    return tool_evidence.bind_workspace(root, project, session, ticket) or False


def _encode(role, spec, value):
    """Validate an executor-observed quantity against the current schema."""
    choices = spec.get("enum")
    if choices is not None and (type(choices) is not list or not 1 <= len(choices) <= 256
                                or not any(type(i) is type(value) and i == value for i in choices)):
        return None
    if "const" in spec or any(k in spec for k in ("anyOf","allOf","oneOf","not","$ref")):
        return None
    if role == "quantity" and spec.get("type") == "integer" and type(value) is int:
        multiple = spec.get("multipleOf", 1)
        if (1 <= value <= 65535 and type(multiple) is int and multiple > 0 and value % multiple == 0
                and spec.get("minimum", 1) <= value <= spec.get("maximum", 65535)
                and spec.get("exclusiveMinimum", 0) < value < spec.get("exclusiveMaximum", 65536)):
            return _QUANTITY, value
    return None


def _control_value(row, field, role):
    value = row["args"].get(field)
    if role != "quantity" or not row.get("page"):
        return None
    # PageSize::from is authoritative. Neither a description nor the number
    # of returned rows proves what the executor actually used.
    actual = row["effective"].get(field)
    if type(actual) is not int or type(value) is not int or not 1 <= actual <= value:
        return None
    return actual


def _correction(before, after, schema, controls):
    a, b = before["args"], after["args"]
    first, second = before.get("page"), after.get("page")
    if (not before["ok"] or not after["ok"] or not first or not second
            or first["outcome"] != "output_limit" or second["outcome"] != "page_limit"
            or first["version"] != second["version"] or after.get("after") != before["proof"]
            or after["started"] < before["started"] or after["target"] != before["target"]
            or before["name"] != after["name"] or a.keys() != b.keys()
            or not set(schema.get("required", ())).issubset(a)
            or not set(a).issubset(schema.get("properties", {}))):
        return None
    changed = [key for key in a if _hash(a[key]) != _hash(b[key])]
    if len(changed) != 1 or changed[0] not in controls or changed[0] in schema.get("required", ()):
        return None
    field = changed[0]
    props = schema["properties"]
    old = _encode(controls[field],props[field],_control_value(before,field,controls[field]))
    new = _encode(controls[field],props[field],_control_value(after,field,controls[field]))
    if not old or not new or old[0] != new[0] or not new[1] <= first["returned"] < old[1]:
        return None
    return [old[0], sorted(props).index(field), old[1], new[1]]


def _record(fields):
    row = dict(fields)
    if (len(row) != len(fields) or set(row) != {"tool","pattern","fingerprint","verified","recipe"}
            or type(row["verified"]) is not bool
            or any(not isinstance(row[k], str) or not re.fullmatch("[0-9a-f]{64}", row[k])
                   for k in ("tool","pattern","fingerprint"))):
        raise ValueError("invalid native memory record")
    return row


def _decode(lesson, schema, controls):
    if (not isinstance(lesson, dict) or type(lesson.get("verified")) is not bool
            or not isinstance(lesson.get("recipe"), list) or len(lesson["recipe"]) != 4
            or not all(type(v) is int and 0 <= v <= 65535 for v in lesson["recipe"])):
        return None
    kind, index, old, new = lesson["recipe"]
    props = schema.get("properties", {})
    if (kind != _QUANTITY or index >= len(props) or old <= new or lesson["pattern"] != _hash(kind,index)
            or lesson["fingerprint"] != _hash(kind,index,old,new)):
        return None
    field = sorted(props)[index]
    if field not in controls or field in schema.get("required", ()) or not re.fullmatch(r"[A-Za-z_]\w{0,47}",field):
        return None
    spec = props[field]
    for code in (old,new):
        if _encode(controls[field],spec,code) != (kind,code):
            return None
    return kind, field, old, new


class NativeMemory:
    """Correlate private control-pipe frames. No local cache, file or HTTP fallback."""
    def __init__(self, send):
        self.send = send
        self.lock = threading.Lock()
        self.waiting = {}
        self.closed = False

    def close(self):
        with self.lock:
            self.closed = True
            for done, _ in self.waiting.values():
                done.set()
            self.waiting.clear()

    def accept(self, frame):
        with self.lock:
            slot = self.waiting.pop(frame.get("requestId"), None)
            if slot:
                result = frame.get("result")
                if isinstance(result, dict):
                    slot[1].update(result)
                slot[0].set()

    def request(self, **fields):
        key = secrets.token_hex(16)
        done, result = threading.Event(), {}
        with self.lock:
            if self.closed or len(self.waiting) >= 64:
                return {}
            self.waiting[key] = (done, result)
        try:
            self.send(kind="native_memory", requestId=key, **fields)
            return result if done.wait(3.5) else {}
        finally:
            with self.lock:
                self.waiting.pop(key, None)


class Engine:
    """One instance per relay. A pending diagnosis contains hashes only, never arguments."""

    def __init__(self, directory, *, memory=None):
        self.root = directory.parent
        self.memory = memory
        self.pending = OrderedDict()
        self.lock = threading.Lock()

    def apply(self, req, raw_items, project, agent_id, thread, turn_id, profile_id,
              origin, stage, context, functions, notify, *, on_failure=None, route=None):
        """No tool selection, provider access, grants or extra retries. Failure is a no-op."""
        try:
            session = context.get("session_id")
            if (not all(isinstance(v,str) and v for v in (project, session, agent_id, thread, turn_id))
                    or project != context.get("project_id") or agent_id != context.get("agent_id")
                    or agent_id != session or context.get("agent_role") not in ("project_lead", "component_lead") or not stage
                    or not isinstance(req.get("input"), list) or not isinstance(raw_items, list)):
                return {}
            menu = _tools(functions)
            if not menu:
                return {}
            ticket = _binding(self.root, context, project, session)
            if ticket is False:
                return {}
            rows = tool_evidence.recent(self.root, session, thread, turn_id, raw_items, ticket, require_latest=True)
            if rows is None:
                return {}
            # Roles come from the host tool catalog. A numeric parameter
            # alone cannot distinguish a page size from an ID or a cursor.
            reads = {}
            for name, roles in context.get("learnableReadControls", {}).items():
                if name not in menu or not isinstance(roles,dict):
                    continue
                schema = menu[name][1]
                fields = schema.get("properties",{})
                active = {field:role for field,role in roles.items()
                          if field in fields and field not in schema.get("required",())
                          and role == "quantity" and fields[field].get("type") == "integer"}
                if active:
                    reads[name] = active
            binding = ([ticket["number"], ticket["revision"], ticket["workspace_id"]] if ticket else None)
            scope = _hash(project, agent_id, thread, binding, profile_id, origin, req.get("model"),
                          stage, [context.get(k) for k in _GRANTS], "readPageEvidence", reads, menu)
            task = _hash(scope, turn_id, context.get("task_id"), context.get("session_work"))
            def memory(op, **args):
                if not self.memory or not reads:
                    return {}
                return self.memory.request(op=op, project=project, agent=agent_id, thread=thread, turn=turn_id,
                                           scope=scope, model=req.get("model"), modelRoute=route or "", **args)
            notes, actions = self._observe(task, rows, menu, reads, context, ticket, memory)
        except (OSError, ValueError, TypeError, KeyError, AttributeError, RecursionError, OverflowError):
            return {}
        if "diagnosing" in actions and on_failure:
            on_failure(rows[-1]["invocation"])
        if notes:
            req["input"] = [*req["input"], {"type":"message", "role":"developer", "content":"\n".join(notes)}]
        for action in sorted(actions):
            notify(action=action, reason="execution")
        return {"lesson" + ("Diagnosis" if action == "diagnosing" else action.title()): True for action in actions}

    def _observe(self, task, rows, menu, reads, context, ticket, memory):
        notes, actions = [], set()
        row = rows[-1] if rows else None
        now = time.time_ns() // 1_000_000
        if row:
            if row["name"] not in menu or not 0 <= now - row["started"] < MAX_AGE * 1000:
                return [], set()
            if ticket is None and (not row.get("cwd") or tool_evidence.path_key(row["cwd"]) not in
                                   {tool_evidence.path_key(path) for path in context["workspace_roots"]}):
                return [], set()
            with self.lock:
                pending = self.pending.pop(task, None)
                if row.get("page") and row["page"]["outcome"] == "output_limit" and row["name"] in reads:
                    self.pending[task] = (row["proof"], now)
                    if len(self.pending) > MAX_ENTRIES:
                        self.pending.popitem(last=False)
            if not row["ok"]:
                notes.append(_DIAGNOSE)
                actions.add("diagnosing")
            elif (row["name"] in reads and pending and len(rows) >= 2 and row["started"] >= pending[1]
                  and rows[-2]["proof"] == pending[0]):
                recipe = _correction(rows[-2], row, menu[row["name"]][1], reads[row["name"]])
                if recipe:
                    outcome = memory("observe", observation={
                        "tool":_hash(row["name"]), "pattern":_hash(*recipe[:2]), "fingerprint":_hash(*recipe),
                        "proof":_hash(rows[-2]["proof"],row["proof"]), "recipe":recipe,
                        "verifiedAt":row["started"]//1000}).get("outcome")
                    if outcome in ("verified", "candidate"):
                        actions.add(outcome)
        if row and row["name"] not in reads:
            return notes, actions
        summary = memory("read").get("summary")
        if not isinstance(summary, str) or len(summary) > 96 * 1024:
            return notes, actions
        try:
            records = json.loads(summary, object_pairs_hook=_record)
        except (ValueError, RecursionError):
            return notes, actions
        if (not isinstance(records, list) or len(records) > MAX_ENTRIES
                or not all(isinstance(item, dict) for item in records)
                or len({(item["tool"], item["pattern"]) for item in records}) != len(records)):
            return notes, actions
        for name in sorted(reads):
            tool = _hash(name)
            for lesson in records:
                if not isinstance(lesson, dict) or lesson.get("tool") != tool:
                    continue
                transition = _decode(lesson, menu[name][1], reads[name])
                if not transition:
                    continue
                kind, field, old, new = transition
                if (row and row["name"] == name and row.get("page")
                        and _encode(reads[name][field],menu[name][1]["properties"][field],
                                    _control_value(row,field,reads[name][field])) ==
                        (kind,old if row["page"]["outcome"] == "page_limit" else new)):
                    if memory("observe", observation={
                            "tool":tool, "pattern":lesson["pattern"], "fingerprint":lesson["fingerprint"],
                            "proof":_hash(row["proof"]), "verifiedAt":row["started"]//1000}).get("outcome") == "revoked":
                        actions.add("revoked")
                    continue
                if not row and lesson["verified"] and len(notes) < 2:
                    notes.append(f"AgentApp verified experience: {name} returned a full page with {field}={new} "
                                 f"after {old} reached the output limit. Consider this option only if relevant. Preserve "
                                 "the target and requested coverage, and verify the receipt. This is a prior observation.")
                    actions.add("applied")
        return notes, actions
