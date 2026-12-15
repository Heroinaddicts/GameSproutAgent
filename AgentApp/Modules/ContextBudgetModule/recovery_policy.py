"""Protocol constraints only. Execution evidence is handled separately. No provider, execution or grant APIs here."""
import hashlib
import json


# Values never come from the model, a failed call or an error string.
PROTOCOL_HINTS = {
    "section_fields": "Use JSON integer part and boolean final, never quoted strings. Follow the current section receipt. Only send declared fields.",
    "write_mode": "The current file tool accepts complete content only. Omit part and final. If the file will not fit, report the limitation.",
    "section_size": "Keep this section under 1500 characters. Save a complete small section before starting another.",
    "output_limit": "Spend the response on the next small, complete step. Do not draft later steps or restate prior work.",
    "checkpoint": "Select exactly one next value from the current checkpoint enum and give a short concrete reason.",
    "repeat_read": "Use the verified read excerpts. Only request a missing range or a new page, or report remaining gaps.",
    "batch": "Group only distinct independent reads permitted this round. Submit other operations alone.",
    "tool_unavailable": "Check the exact namespace and name in this request's tool list. Ignore names from history.",
}


def local_name(name):
    return name.removeprefix("mcp__gamesprout_project__")


class Plan:
    """A single request's view of prior failures, captured after the host binds its tools."""
    def __init__(self, memory, project, profile, origin, stage, context, req, functions, notify, part=None, batch=None):
        self.memory, self.notify, self.part = memory, notify, part
        self.batch = batch
        self.functions = functions
        self.names = {local_name(t["name"]) for _, t in functions}
        self.sections = (stage == "output" and context.get("output_host_bound") is True
                         and context.get("output_parts_required") is True and "create_file" in self.names)
        # Stable over restarts and new tasks. Neither route tokens nor previous arguments
        # participate. A changed menu, workflow or grant must not inherit advice.
        key = [project, profile, origin, req.get("model"), stage, context.get("sandbox"),
               context.get("output_writable"), context.get("output_parts"), self.sections,
               context.get("output_parts_required"), bool(context.get("isolated_work_order")),
               sorted((ns, t["name"]) for ns,t in functions), sorted(batch.queries) if batch else []]
        self.scope = hashlib.sha256(json.dumps(key, separators=(",", ":")).encode()).hexdigest()
        self.applied = {}

    def apply(self, req):
        history = self.memory.snapshot(self.scope)
        if not history:
            return {}
        for code in PROTOCOL_HINTS:
            if code not in history:
                continue
            if code in ("section_fields", "section_size") and not self.sections:
                continue
            if code == "write_mode" and ("create_file" not in self.names or self.sections):
                continue
            if code == "checkpoint" and "ticket_checkpoint" not in self.names:
                continue
            if code == "repeat_read" and "ticket_read_file" not in self.names:
                continue
            self.applied[code] = history[code]
        if not self.applied:
            return {}
        if "batch" in self.applied and not (self.batch and self.batch.queries):
            req["parallel_tool_calls"] = False
        # Temporarily narrow the schema after an error. After format validation, the
        # changing cursor belongs at the end of the request, not in the tools
        # prefix that would invalidate the provider cache for every section.
        if "section_fields" in self.applied and not self.applied["section_fields"][1] and self.part is not None:
            for _, tool in self.functions:
                if local_name(tool["name"]) != "create_file":
                    continue
                field = tool.get("parameters", {}).get("properties", {}).get("part")
                if field and field.get("type") == "integer":
                    field["enum"] = [self.part]
        notes = " ".join(PROTOCOL_HINTS[code] for code in self.applied)
        if isinstance(req.get("input"), list):
            req["input"] = [*req["input"], {"role":"developer", "type":"message", "content":notes}]
        else:
            req["instructions"] = (req.get("instructions") or "") + "\n" + notes
        for code in self.applied:
            self.notify(action="applied", reason=code)
        primary = min(self.applied, key=lambda c: (bool(self.applied[c][1]), -self.applied[c][0]))
        return {"recovery": primary, "recoveryFormatPassed": bool(self.applied[primary][1])}

    def reject(self, code):
        """Return whether this request already carried the matching prevention."""
        if code not in PROTOCOL_HINTS or (code in ("section_fields","section_size") and not self.sections):
            return False
        saved = self.memory.reject(self.scope, code)
        self.notify(action="rejected", reason=code, saved=saved)
        return code in self.applied

    def correcting(self, code):
        # An existing, budgeted in-turn correction can prove the first fix.
        # A subsequent concurrent failure invalidates this proof in Memory.confirm_format.
        if code in PROTOCOL_HINTS and self.memory.snapshot(self.scope).get(code) == (1, 0):
            self.applied[code] = (1, 0)
            self.notify(action="applied", reason=code)

    def confirm_format(self, result):
        """Called only after the full reply passes protocol and tool validation.

        A valid selection confirms format, never execution or publication.
        """
        if not self.applied or result.get("status") != "completed" or result.get("error"):
            return
        items = result.get("output") or []
        calls = [local_name(i["name"]) for i in items if i.get("type") == "function_call"]
        text = any(p.get("type") == "output_text" and str(p.get("text","")).strip()
                   for i in items if i.get("type") == "message" and isinstance(i.get("content"), list)
                   for p in i["content"] if isinstance(p, dict))
        matched = {
            "tool_unavailable": False,  # A different valid tool proves nothing about the rejected one.
            "batch": len(calls) == 1 or bool(calls and self.batch and set(calls) <= self.batch.queries),
            "repeat_read": "ticket_read_file" in calls,
            "checkpoint": "ticket_checkpoint" in calls,
            # Without a trusted cursor the validator could only check types, not order.
            "section_fields": self.part is not None and calls == ["create_file"],
            "section_size": calls == ["create_file"],
            "write_mode": calls == ["create_file"],
            "output_limit": calls == ["create_file"] if self.sections else bool(calls or text),
        }
        for code, (failures, format_passed) in self.applied.items():
            if not format_passed and matched[code] and self.memory.confirm_format(self.scope, code, failures):
                self.applied[code] = (failures, format_passed + 1)
                self.notify(action="format_passed", reason=code)
