"""Derive bounded advice from host execution evidence on normal inferences only."""
from collections import OrderedDict
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import threading
import time


def _sibling(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


tool_evidence = _sibling("tool_evidence")
verified_lessons = _sibling("verified_lessons")

# Trusted control roles, independent of error text. A JSON type alone does not
# distinguish a result count from an ID, a cursor, or an operation selector.
_CONTROLS = {
    "read_file":{"line_count":"quantity"}, "ticket_read_file":{"line_count":"quantity"},
    **{name:{"limit":"quantity"} for name in (
        "list_directory", "search_text", "ticket_list_directory", "ticket_search_text",
        "ticket_find_files", "rea_inspect")},
}
_QUANTITY, _BOOLEAN, _CHOICE = 1, 2, 3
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
           "isolated_work_order", "isolated_executor", "dispatch_only")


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
    """Only small quantities or indexes into the current schema can survive a turn."""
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
    if role == "presentation":
        if spec.get("type") == "boolean" and type(value) is bool:
            return _BOOLEAN, int(value)
        if (spec.get("type") == "string" and type(value) is str and choices
                and all(type(i) is str for i in choices) and len(set(choices)) == len(choices)):
            return _CHOICE, choices.index(value)
    return None


def _correction(failed, success, schema, controls):
    a, b = failed["args"], success["args"]
    if (failed["ok"] or not success["ok"] or success.get("after") != failed["proof"]
            or success["started"] < failed["started"] or success["target"] != failed["target"]
            or failed["name"] != success["name"] or a.keys() != b.keys()
            or not set(schema.get("required", ())).issubset(a)
            or not set(a).issubset(schema.get("properties", {}))):
        return None
    changed = [key for key in a if _hash(a[key]) != _hash(b[key])]
    if len(changed) != 1 or changed[0] not in controls or changed[0] in schema.get("required", ()):
        return None
    field = changed[0]
    props = schema["properties"]
    old = _encode(controls[field],props[field],a[field])
    new = _encode(controls[field],props[field],b[field])
    if not old or not new or old[0] != new[0] or old == new:
        return None
    return [[old[0], sorted(props).index(field), old[1], new[1]]]


def _decode(lesson, schema, controls):
    if len(lesson["recipe"]) != 1:
        return None
    kind, index, old, new = lesson["recipe"][0]
    props = schema.get("properties", {})
    if (index >= len(props) or old == new or lesson["pattern"] != _hash(kind,index)
            or lesson["fingerprint"] != _hash(kind,index,old,new)):
        return None
    field = sorted(props)[index]
    if field not in controls or field in schema.get("required", ()) or not re.fullmatch(r"[A-Za-z_]\w{0,47}",field):
        return None
    spec = props[field]
    for code in (old,new):
        if kind == _QUANTITY:
            value = code
        else:
            choices = [False,True] if kind == _BOOLEAN else spec.get("enum",[])
            if code >= len(choices):
                return None
            value = choices[code]
        if _encode(controls[field],spec,value) != (kind,code):
            return None
    return kind, field, old, new


def _display(kind, value):
    if kind == _CHOICE:
        return f"enum option #{value+1} (one-based)"
    if kind == _BOOLEAN:
        return "true" if value else "false"
    return str(value)


class Engine:
    """One instance per relay. A pending diagnosis contains hashes only, never arguments."""

    def __init__(self, directory, *, controls=None):
        self.root = directory.parent
        self.store = verified_lessons.Store(directory / "verified-lessons.json")
        self.controls = {name:dict(roles) for name,roles in (controls if controls is not None else _CONTROLS).items()}
        self.pending = OrderedDict()
        self.lock = threading.Lock()

    def apply(self, req, raw_items, project, agent_id, thread, turn_id, profile_id,
              origin, stage, context, functions, notify, *, on_failure=None):
        """No tool selection, provider access, grants or extra retries. Failure is a no-op."""
        try:
            session = context.get("session_id")
            if (not all(isinstance(v,str) and v for v in (project, session, agent_id, thread, turn_id))
                    or project != context.get("project_id") or agent_id != context.get("agent_id")
                    or agent_id != session or not context.get("agent_role") or not stage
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
            reads = set(menu).intersection(context.get("_lesson_read_tools", ()), self.controls)
            binding = ([ticket["number"], ticket["revision"], ticket["workspace_id"]] if ticket else None)
            scope = _hash(project, agent_id, thread, binding, profile_id, origin, req.get("model"),
                          stage, [context.get(k) for k in _GRANTS], {k:self.controls[k] for k in reads}, menu)
            task = _hash(scope, turn_id, context.get("task_id"), context.get("session_work"))
            with self.lock:
                notes, actions = self._observe(scope, task, _hash(thread,turn_id), rows, menu, reads, context, ticket)
        except (OSError, ValueError, TypeError, KeyError, AttributeError, RecursionError, OverflowError):
            return {}
        if "diagnosing" in actions and on_failure:
            on_failure(rows[-1]["invocation"])
        if notes:
            req["input"] = [*req["input"], {"type":"message", "role":"developer", "content":"\n".join(notes)}]
        for action in sorted(actions):
            notify(action=action, reason="execution")
        return {"lesson" + ("Diagnosis" if action == "diagnosing" else action.title()): True for action in actions}

    def _observe(self, scope, task, turn, rows, menu, reads, context, ticket):
        notes, actions = [], set()
        row = rows[-1] if rows else None
        now = time.time_ns() // 1_000_000
        if row:
            if row["name"] not in menu or not 0 <= now - row["started"] < verified_lessons.MAX_AGE * 1000:
                return [], set()
            if ticket is None and (not row.get("cwd") or os.path.normcase(os.path.normpath(row["cwd"])) not in
                                   {os.path.normcase(os.path.normpath(path)) for path in context["workspace_roots"]}):
                return [], set()
            pending = self.pending.pop(task, None)
            if not row["ok"]:
                notes.append(_DIAGNOSE)
                actions.add("diagnosing")
                if row["name"] in reads:
                    self.pending[task] = (row["proof"], now)
                    if len(self.pending) > verified_lessons.MAX_ENTRIES:
                        self.pending.popitem(last=False)
            elif (row["name"] in reads and pending and len(rows) >= 2 and row["started"] >= pending[1]
                  and rows[-2]["proof"] == pending[0]):
                recipe = _correction(rows[-2], row, menu[row["name"]][1], self.controls[row["name"]])
                if recipe:
                    kind,index,old,new = recipe[0]
                    proof = _hash(rows[-2]["proof"],row["proof"])
                    status = self.store.put(scope, _hash(row["name"]), _hash(kind,index,old,new),
                                            _hash(kind,index),proof,recipe,turn,verified_at=row["started"]//1000)
                    if status:
                        actions.add(status)
        for name in sorted(reads):
            tool = _hash(name)
            for lesson in self.store.lookup(scope, tool, exclude_turn=None if row else turn):
                transition = _decode(lesson, menu[name][1], self.controls[name])
                if not transition:
                    continue
                kind, field, old, new = transition
                if (row and row["name"] == name
                        and _encode(self.controls[name][field],menu[name][1]["properties"][field],
                                    row["args"].get(field)) == (kind,old if row["ok"] else new)):
                    if self.store.forget(scope,tool,lesson["pattern"]):
                        actions.add("revoked")
                    continue
                if not row and lesson["verified"] and len(notes) < 2:
                    notes.append(f"AgentApp verified experience: {name} previously succeeded with {field}={_display(kind,new)} "
                                 f"after {_display(kind,old)} failed. Consider this option only if relevant. Preserve "
                                 "the target and requested coverage, and verify the receipt. This is a prior observation.")
                    actions.add("applied")
        return notes, actions
