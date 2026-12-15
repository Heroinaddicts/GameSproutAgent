"""A non-executable Responses receipt for a single, fully buffered rejected selection.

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


def _events(body):
    # Strict subset of SSE. Ambiguous framing is never a reason to recover.
    ended = False
    sequence = None
    for packet in body.replace(b"\r\n", b"\n").split(b"\n\n"):
        if not packet:
            continue
        data, kind = [], None
        for line in packet.split(b"\n"):
            if line.startswith(b"data:"):
                data.append(line[5:].strip())
            elif line.startswith(b"event:") and kind is None:
                kind = line[6:].strip().decode("ascii")
            elif line and not line.startswith(b":"):
                raise ValueError("unknown frame")
        if not data and not kind:
            continue
        if ended:
            raise ValueError("trailing frames")
        if data == [b"[DONE]"] and kind is None:
            ended = True
            continue
        event = _object(b"\n".join(data).decode("utf-8"))
        if kind is not None and event.get("type") != kind:
            raise ValueError("conflicting event")
        if "sequence_number" in event:
            number = event["sequence_number"]
            if type(number) is not int or number < 0 or sequence is not None and number != sequence + 1:
                raise ValueError("out of order")
            sequence = number
        yield event


def _selection(body):
    added = done = result = response_id = None
    deltas = []
    arguments = None
    for event in _events(body):
        kind = event["type"]
        if (result is not None or event.get("error") or type(event.get("output_index", 0)) is not int
                or event.get("output_index", 0) != 0):
            return None
        if "response" in event:
            info = event["response"]
            if ("item" in event or not isinstance(info, dict) or info.get("error") or info.get("incomplete_details")
                    or not isinstance(info.get("id"), str) or not info["id"]
                    or response_id and (kind == "response.created" or info["id"] != response_id)):
                return None
            response_id = info["id"]
            if kind == "response.completed":
                if done is None or info.get("status") != "completed" or info.get("output") != [done]:
                    return None
                result = info
            elif (kind not in ("response.created", "response.in_progress") or info.get("output")
                  or done or added or info.get("status") not in (None, "in_progress")):
                return None
        elif kind in ("response.output_item.added", "response.output_item.done"):
            item = event["item"]
            if (not isinstance(item, dict) or item.get("type") != "function_call" or done
                    or item.get("error") or item.get("incomplete_details")
                    or not isinstance(item.get("namespace", ""), str)):
                return None
            if kind == "response.output_item.added":
                if added or item.get("arguments") not in (None, "") or item.get("status") not in (None, "in_progress"):
                    return None
                added = item
                continue
            text = item["arguments"]
            if (not isinstance(text, str) or not isinstance(item.get("name"), str) or not item["name"]
                    or item["name"] == NAME or item.get("status") != "completed"
                    or added and any(added.get(k) != item.get(k) for k in ("id", "name", "namespace", "call_id"))
                    or deltas and "".join(deltas) != text or arguments is not None and arguments != text):
                return None
            _object(text)
            done = item
        elif kind in ("response.function_call_arguments.delta", "response.function_call_arguments.done"):
            if ("item" in event or not added or done or arguments is not None or not added.get("id")
                    or added["id"] != event["item_id"]):
                return None
            if kind.endswith(".delta"):
                deltas.append(event["delta"])
            else:
                arguments = event["arguments"]
                if not isinstance(arguments, str):
                    return None
        else:
            return None
    return result


def build(body, req, *, started=False):
    """Return (safe SSE bytes, call ID), or None if any evidence is ambiguous."""
    if (started or not isinstance(req, dict) or req.get("stream") is not True
            or not isinstance(body, bytes) or not body.endswith((b"\n\n", b"\r\n\r\n"))
            or not isinstance(req.get("input"), list)):
        return None
    try:
        if NAME in json.dumps(req.get("tools", [])):
            return None
        info = _selection(body)
        if not info:
            return None
        upstream_id = info["output"][0]["call_id"]
        if (not isinstance(upstream_id, str) or not _ID.fullmatch(upstream_id)
                or any(not isinstance(i, dict) or i.get("call_id") == upstream_id for i in req["input"])):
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
        if key == upstream_id or any(i.get("call_id") == key for i in req["input"]):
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
