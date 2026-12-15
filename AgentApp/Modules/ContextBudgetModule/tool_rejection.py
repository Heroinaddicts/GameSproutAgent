"""One non-executable Responses receipt for a fully buffered rejected selection.

Only the caller can authorize a recovery step. This module cannot execute a
tool, contact a model, or grant a permission. It retains no model arguments.
"""
import json
import re
import uuid


NAME = "gamesprout_rejected_no_execution"
_ID = re.compile(r"[A-Za-z0-9_-]{1,128}")
_HOST_ID = re.compile(r"call_[0-9a-f]{32}")


def matching_output(items, call_id):
    """Check the native Codex unsupported-call result against a host-held ID."""
    if (not isinstance(items, list) or len(items) < 2 or not isinstance(call_id, str)
            or not _HOST_ID.fullmatch(call_id) or not all(isinstance(i, dict) for i in items)
            or any(i.get("call_id") == call_id for i in items[:-2])):
        return False
    call, output = items[-2:]
    return (call.get("type") == "function_call" and call.get("name") == NAME
            and call.get("namespace") in (None, "") and call.get("status") == "completed"
            and call.get("arguments") == "{}" and call.get("call_id") == call_id
            and output.get("type") == "function_call_output" and output.get("call_id") == call_id
            and output.get("output") == "unsupported call: " + NAME)


def _unique(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("ambiguous object")
    return obj


def _invalid(_):
    raise ValueError("invalid constant")


def _object(text):
    value = json.loads(text, object_pairs_hook=_unique, parse_constant=_invalid)
    if not isinstance(value, dict):
        raise ValueError("expected object")
    return value


def _events(body, batch):
    # Strict subset of SSE. Ambiguous framing is never a reason to recover.
    ended = False
    sequence = None
    numbered = None
    for packet in body.replace(b"\r\n", b"\n").split(b"\n\n"):
        if not packet:
            continue
        if batch and b"\r" in packet:
            raise ValueError("ambiguous line ending")
        data, kind = [], None
        for line in packet.split(b"\n"):
            if line.startswith(b"data:"):
                data.append(line[5:].strip())
            elif line.startswith(b"event:") and kind is None:
                kind = line[6:].strip().decode("ascii")
            elif line and not line.startswith(b":"):
                raise ValueError("unknown frame")
        if not data and kind is None:
            continue
        if ended:
            raise ValueError("trailing frames")
        if data == [b"[DONE]"] and kind is None:
            ended = True
            continue
        event = _object(b"\n".join(data).decode("utf-8"))
        if kind is not None and event.get("type") != kind:
            raise ValueError("conflicting event")
        if batch:
            if numbered is None:
                numbered = "sequence_number" in event
            elif numbered != ("sequence_number" in event):
                raise ValueError("partial event numbering")
        if "sequence_number" in event:
            number = event["sequence_number"]
            if type(number) is not int or number < 0 or sequence is not None and number != sequence + 1:
                raise ValueError("out of order")
            sequence = number
        yield event


_IDENTITY = ("id", "call_id", "name", "namespace")
_ITEM_FIELDS = {*_IDENTITY, "type", "arguments", "status"}
_FRAME_FIELDS = {"type", "sequence_number", "output_index", "item_id", "response_id"}


class _Call:
    """Argument fragments belong to exactly one output slot."""

    def __init__(self):
        self.added = self.done = self.arguments = None
        self.deltas = []

    def observe(self, event, batch):
        kind = event["type"]
        if self.done is not None:
            return False
        if kind in ("response.function_call_arguments.delta", "response.function_call_arguments.done"):
            if ("item" in event or not self.added or self.arguments is not None
                    or not self.added.get("id") or self.added["id"] != event["item_id"]):
                return False
            delta = kind.endswith(".delta")
            field = "delta" if delta else "arguments"
            if batch and (event.keys() - _FRAME_FIELDS - {field, "name", "namespace", "call_id", "obfuscation"}
                          or any(k in event and event[k] != self.added.get(k) for k in ("name", "namespace", "call_id"))):
                return False
            if not isinstance(event[field], str):
                return False
            if delta:
                self.deltas.append(event[field])
            else:
                self.arguments = event[field]
            return True
        if kind not in ("response.output_item.added", "response.output_item.done"):
            return False
        item = event["item"]
        if (not isinstance(item, dict) or item.get("type") != "function_call" or item.get("error")
                or item.get("incomplete_details") or not isinstance(item.get("namespace", ""), str)):
            return False
        if batch and (event.keys() - _FRAME_FIELDS - {"item"} or item.keys() - _ITEM_FIELDS
                      or "item_id" in event and event["item_id"] != item["id"]
                      or "id" in item and not _ID.fullmatch(item["id"])
                      or not isinstance(item.get("name"), str) or not item["name"].strip()
                      or NAME in item.get("namespace", "") or NAME in item["name"]):
            return False
        if kind == "response.output_item.added":
            if self.added or item.get("arguments") not in (None, "") or item.get("status") not in (None, "in_progress"):
                return False
            self.added = item
            return True
        text = item["arguments"]
        if (not isinstance(text, str) or not isinstance(item.get("name"), str) or not item["name"]
                or item["name"] == NAME or item.get("status") != "completed"
                or self.added and any(self.added.get(k) != item.get(k) for k in _IDENTITY)
                or self.deltas and "".join(self.deltas) != text or self.arguments is not None and self.arguments != text
                or batch and self.deltas and self.arguments is None):
            return False
        _object(text)
        self.done = item
        return True


def _selection(body, batch):
    result = response_id = None
    calls, finished = {}, []
    for event in _events(body, batch):
        kind = event["type"]
        index = event.get("output_index", 0)
        if (result is not None or event.get("error") or type(index) is not int or index < 0
                or not batch and index != 0):
            return None
        if "response" in event:
            info = event["response"]
            if ("item" in event or not isinstance(info, dict) or info.get("error") or info.get("incomplete_details")
                    or not isinstance(info.get("id"), str) or not info["id"]
                    or response_id and (kind == "response.created" or info["id"] != response_id)):
                return None
            if batch and (event.keys() - {"type", "response", "sequence_number", "response_id"}
                          or event.get("response_id", info["id"]) != info["id"] or not _ID.fullmatch(info["id"])
                          or info.get("error") is not None or info.get("incomplete_details") is not None
                          or info.keys() & {"output_text", "content", "item", "delta", "message", "refusal"}
                          or isinstance(info.get("text"), str) or not isinstance(info.get("output", []), list)):
                return None
            response_id = info["id"]
            if kind == "response.completed":
                if (len(finished) < (2 if batch else 1) or len(finished) != len(calls)
                        or info.get("status") != "completed" or info.get("output") != finished):
                    return None
                result = info
            elif (kind not in ("response.created", "response.in_progress") or info.get("output")
                  or calls or info.get("status") not in (None, "in_progress")):
                return None
            continue
        if batch and "output_index" not in event:
            return None
        if batch and "response_id" in event:
            if not _ID.fullmatch(event["response_id"]) or response_id and event["response_id"] != response_id:
                return None
            response_id = event["response_id"]
        if index not in calls:
            calls[index] = _Call()
        call = calls[index]
        if not call.observe(event, batch):
            return None
        if call.done is not None:
            # Codex dispatches item.done in arrival order. The terminal snapshot
            # must attest to that same order, even for interleaved deltas.
            if index != len(finished):
                return None
            finished.append(call.done)
    return result


def build(body, req, *, started=False, batch=False):
    """Return (safe SSE bytes, call ID) only for a complete, unreleased selection.

    The relay authorizes the menu and correction budget before opting into
    batch mode. A rejected batch gets one native hand-off, never one per call.
    """
    if (started or type(batch) is not bool or not isinstance(req, dict) or req.get("stream") is not True
            or not isinstance(body, bytes) or not body.endswith((b"\n\n", b"\r\n\r\n"))
            or not isinstance(req.get("input"), list)):
        return None
    try:
        if NAME in json.dumps(req.get("tools", [])):
            return None
        info = _selection(body, batch)
        if not info:
            return None
        upstream = {info["id"]} if batch else set()
        for item in info["output"]:
            identities = [item["call_id"]]
            if batch and "id" in item:
                identities.append(item["id"])
            for identity in identities:
                if not _ID.fullmatch(identity) or identity in upstream:
                    return None
                upstream.add(identity)
        if any(not isinstance(i, dict) or i.get("call_id") in upstream
               or batch and i.get("id") in upstream for i in req["input"]):
            return None
        # Copy only numeric usage. Never forward untrusted names, IDs, arguments,
        # deltas, metadata or even the upstream response's cached continuation ID.
        usage = info.get("usage")
        if usage is not None:
            if not isinstance(usage, dict):
                return None
            counts = {k: usage[k] for k in ("input_tokens", "output_tokens", "total_tokens") if k in usage}
            if any(type(n) is not int or n < 0 for n in counts.values()):
                return None
            if "input_tokens" in counts and "output_tokens" in counts:
                counts.setdefault("total_tokens", counts["input_tokens"] + counts["output_tokens"])
            usage = counts
        # Only the relay and the native thread should know this hand-off ID.
        key = "call_" + uuid.uuid4().hex
        if key in upstream or any(i.get("call_id") == key or batch and i.get("id") == key for i in req["input"]):
            return None
        suffix = uuid.uuid4().hex
        item = dict(type="function_call", id="fc_" + suffix, status="completed",
                    name=NAME, arguments="{}", call_id=key)
        response = dict(id="resp_" + suffix, status="completed", output=[item], usage=usage)
        events = [dict(type="response.created", response=dict(id=response["id"], status="in_progress", output=[])),
                  dict(type="response.output_item.done", item=item, output_index=0),
                  dict(type="response.completed", response=response)]
        return b"".join(b"data: " + json.dumps(e).encode() + b"\n\n" for e in events), key
    except (ValueError, TypeError, KeyError, RecursionError):
        return None
