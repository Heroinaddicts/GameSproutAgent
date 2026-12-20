"""Strict eligibility of an unreleased native correction. No generated tool or SSE."""
import json
import math
import re


HEADER = "X-GameSprout-Correction"
_ID = re.compile(r"[A-Za-z0-9_-]{1,128}")


class _Rejected(ValueError):
    """Only fixed diagnostic codes may escape the verifier."""


def _unique(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise _Rejected("duplicate_argument_field")
    return obj


def invalid_constant(_):
    raise ValueError("invalid constant")


def _number(token):
    # JSON has no tuple. Tag the literal so bools, arrays and rounded floats
    # cannot compare equal to a different argument. Never rewrite the call.
    if not math.isfinite(float(token)):
        raise _Rejected("invalid_arguments")
    return ("number", token)


def _arguments(text):
    if not isinstance(text, str):
        raise _Rejected("invalid_arguments")
    try:
        value = json.loads(text, object_pairs_hook=_unique, parse_constant=invalid_constant,
                           parse_int=_number, parse_float=_number)
        if not isinstance(value, dict):
            raise _Rejected("invalid_arguments")
        return value
    except _Rejected:
        raise
    except (ValueError, RecursionError, OverflowError):
        raise _Rejected("invalid_arguments") from None


def strict_events(body):
    # Strict subset of SSE. Ambiguous framing is never a reason to recover.
    ended = False
    sequence = None
    numbered = None
    for lines, event in body.frames:
        kind = None
        for raw in lines:
            line = raw.removesuffix(b"\n").removesuffix(b"\r")
            if b"\r" in line:
                raise _Rejected("ambiguous_framing")
            if line.startswith(b"event:") and kind is None:
                kind = line[6:].strip().decode("ascii")
            elif line and not line.startswith((b":", b"data:")):
                raise _Rejected("unexpected_frame")
        if event is None and kind is None:
            continue
        if ended:
            raise _Rejected("trailing_frame")
        if event == b"[DONE]" and kind is None:
            ended = True
            continue
        if not isinstance(event, dict) or kind is not None and event.get("type") != kind:
            raise _Rejected("event_type_conflict")
        if numbered is None:
            numbered = "sequence_number" in event
        elif numbered != ("sequence_number" in event):
            raise _Rejected("partial_sequence")
        if "sequence_number" in event:
            number = event["sequence_number"]
            if type(number) is not int or number < 0 or sequence is not None and number != sequence + 1:
                raise _Rejected("sequence_conflict")
            sequence = number
        yield event


_ITEM_FIELDS = {"id", "call_id", "name", "namespace", "type", "arguments", "status",
                "encrypted_content", "encrypted_function_args", "internal_chat_message_metadata_passthrough"}
_FRAME_FIELDS = {"type", "sequence_number", "output_index", "item_id", "response_id", "obfuscation"}


def _identity(value, code):
    if not isinstance(value, str) or not _ID.fullmatch(value):
        raise _Rejected(code)
    return value


def _item_identity(known, item, event):
    # Wire IDs are optional. Every occurrence still binds the slot, even if
    # only one copy supplies an ID or the terminal snapshot omits it.
    for value in (item.get("id"), event.get("item_id")):
        if value is None:
            continue
        identity = _identity(value, "invalid_item_id")
        if known is not None and known != identity:
            raise _Rejected("item_id_conflict")
        known = identity
    return known


def _completed_arguments(item):
    if item.get("status") not in (None, "completed") or item.get("error") or item.get("incomplete_details"):
        raise _Rejected("incomplete_item")
    return _arguments(item.get("arguments"))


class _Call:
    """Bind added, argument fragments, done and terminal data to one output slot."""

    def __init__(self):
        self.added = self.done = self.arguments = None
        self.item_id = self.call_id = self.name = None
        self.deltas = []

    def _bind(self, item, event):
        if not isinstance(item, dict) or item.get("type") != "function_call":
            raise _Rejected("unexpected_item")
        if (item.keys() - _ITEM_FIELDS or item.get("namespace") not in (None, "")
                or any(item.get(k) is not None for k in ("encrypted_content", "encrypted_function_args",
                                                        "internal_chat_message_metadata_passthrough"))):
            raise _Rejected("unsupported_call_fields")
        call_id = _identity(item.get("call_id"), "invalid_call_id")
        name = item.get("name")
        if not isinstance(name, str) or not name.strip():
            raise _Rejected("invalid_name")
        if self.call_id is not None and call_id != self.call_id or event.get("call_id", call_id) != call_id:
            raise _Rejected("call_id_conflict")
        if self.name is not None and self.name != name:
            raise _Rejected("name_conflict")
        self.call_id, self.name = call_id, name
        self.item_id = _item_identity(self.item_id, item, event)
        if self.item_id == self.call_id:
            raise _Rejected("duplicate_identity")

    def observe(self, event):
        kind = event["type"]
        if self.done is not None:
            raise _Rejected("repeated_item")
        if kind in ("response.function_call_arguments.delta", "response.function_call_arguments.done"):
            if not self.added or self.arguments is not None:
                raise _Rejected("argument_order")
            if not self.item_id or event.get("item_id") != self.item_id:
                raise _Rejected("item_id_conflict")
            delta = kind.endswith(".delta")
            field = "delta" if delta else "arguments"
            if event.keys() - _FRAME_FIELDS - {field, "name", "namespace", "call_id"}:
                raise _Rejected("unexpected_argument_fields")
            if event.get("call_id", self.call_id) != self.call_id:
                raise _Rejected("call_id_conflict")
            if event.get("name", self.name) != self.name or event.get("namespace") not in (None, ""):
                raise _Rejected("name_conflict")
            if not isinstance(event.get(field), str):
                raise _Rejected("invalid_arguments")
            if delta:
                self.deltas.append(event[field])
            else:
                self.arguments = _arguments(event[field])
                if self.deltas and _arguments("".join(self.deltas)) != self.arguments:
                    raise _Rejected("argument_conflict")
            return
        if kind not in ("response.output_item.added", "response.output_item.done"):
            raise _Rejected("unexpected_event")
        if event.keys() - _FRAME_FIELDS - {"item", "call_id"}:
            raise _Rejected("unexpected_item_fields")
        item = event.get("item")
        self._bind(item, event)
        if kind == "response.output_item.added":
            if self.added or item.get("arguments") not in (None, "") or item.get("status") not in (None, "in_progress"):
                raise _Rejected("invalid_added_item")
            self.added = item
            return
        if self.deltas and self.arguments is None:
            raise _Rejected("incomplete_arguments")
        self._finish(item)
        self.done = item

    def _finish(self, item):
        arguments = _completed_arguments(item)
        if self.arguments is not None and self.arguments != arguments:
            raise _Rejected("argument_conflict")
        self.arguments = arguments

    def confirm(self, item):
        self._bind(item, {})
        self._finish(item)


def same_completed_call(done, snapshot):
    """Compare a dispatched pair, without imposing correction-only restrictions.

    The relay checks the menu, order, whole-response identities and replay.
    Namespaces and opaque metadata must remain intact, even if a pair would
    be ineligible for an entirely new selection.
    """
    if not isinstance(done, dict) or not isinstance(snapshot, dict):
        return False
    try:
        if (done.get("type") != "function_call"
                or any(not isinstance(done.get(k), str) or not done[k].strip() for k in ("name", "call_id"))
                or any(item.get("id") is not None and (not isinstance(item["id"], str) or not item["id"])
                       for item in (done, snapshot))):
            return False
        if done.get("id") and snapshot.get("id") and done["id"] != snapshot["id"]:
            return False
        if _completed_arguments(done) != _completed_arguments(snapshot):
            return False

        def fields(item):
            metadata = {k: v for k, v in item.items()
                        if k not in ("arguments", "status", "id")
                        and not (k == "namespace" and v in ("", None))
                        and not (k in ("encrypted_content", "encrypted_function_args",
                                       "internal_chat_message_metadata_passthrough") and v is None)}
            # A plain dict comparison would treat True as the number 1.
            return json.dumps(metadata, sort_keys=True, allow_nan=False)

        return fields(done) == fields(snapshot)
    except (ValueError, TypeError, RecursionError, OverflowError):
        return False


class _Progress:
    """An unreleased assistant/analysis prefix. It can never count as an operation."""

    def __init__(self, kind):
        self.kind = kind
        self.added = self.done = self.item_id = None
        self.fragments = {}
        self.open_parts = set()
        self.closed_parts = set()
        self.closed_text = set()

    @staticmethod
    def part(part, text_kind):
        return (isinstance(part,dict) and part.get("type") == text_kind and isinstance(part.get("text"),str)
                and not part.keys() - {"type","text","annotations","logprobs"}
                and part.get("annotations") in (None, []) and part.get("logprobs") in (None, []))

    def confirm(self, item):
        # Both copies must be valid, complete progress items. Empty display
        # metadata is optional, while the role, phase and payload must agree.
        other = _Progress(self.kind)
        other.item_id = self.item_id
        if not other.observe({"type":"response.output_item.done", "item":item}):
            raise _Rejected("invalid_progress")
        self.item_id = other.item_id

        def payload(value):
            return (value.get("encrypted_content"),
                    tuple(p["text"] for p in value.get("content") or []),
                    tuple(p["text"] for p in value.get("summary") or []))
        if payload(other.done) != payload(self.done):
            raise _Rejected("progress_conflict")

    def observe(self, event):
        if self.done:
            return False
        kind = event["type"]
        message = self.kind == "message"
        text_kind = "output_text" if message else "reasoning_text"
        if kind in ("response.output_item.added","response.output_item.done"):
            item = event.get("item")
            if (event.keys() - _FRAME_FIELDS - {"item"} or not isinstance(item, dict)
                    or item.get("type") != self.kind):
                return False
            self.item_id = _item_identity(self.item_id, item, event)
            fields = {"role","phase"} if message else {"summary"}
            if (item.keys() - {"id","type","status","content","encrypted_content",
                              "internal_chat_message_metadata_passthrough"} - fields
                    or item.get("internal_chat_message_metadata_passthrough") is not None
                    or message and item.get("encrypted_content") is not None
                    or message and (item.get("role") != "assistant" or item.get("phase") not in (None,"commentary"))
                    or item.get("encrypted_content") is not None and not isinstance(item["encrypted_content"],str)):
                return False
            for field, expected in (("content",text_kind), ("summary","summary_text")):
                parts = item.get(field,[])
                if parts is None and not message and field == "content":
                    continue
                if not isinstance(parts,list) or not all(self.part(p,expected) for p in parts):
                    return False
            if kind.endswith(".added"):
                if (self.added or item.get("status") not in (None,"in_progress")
                        or item.get("content") or item.get("summary")):
                    return False
                self.added = item
            else:
                if (self.open_parts or message and (item.get("phase") != "commentary" or not item.get("content"))
                        or item.get("status") not in (None,"completed") or any(
                            "".join(parts) != item[field][i]["text"] for (field,i),parts in self.fragments.items())):
                    return False
                self.done = item
            return True
        if not self.added or not self.item_id or event.get("item_id",self.item_id) != self.item_id:
            return False
        stem, _, action = kind.rpartition(".")
        summary = not message and stem in ("response.reasoning_summary_text","response.reasoning_summary_part")
        field = "summary" if summary else "content"
        index = field + "_index"
        n = event.get(index,0)
        if type(n) is not int or n < 0:
            return False
        extra = event.keys() - _FRAME_FIELDS - {index}
        slot = field,n
        if slot in self.closed_parts:
            return False
        if stem == ("response.reasoning_summary_part" if summary else "response.content_part"):
            if (action not in ("added","done") or extra != {"part"}
                    or not self.part(event["part"],"summary_text" if summary else text_kind)):
                return False
            text = event["part"]["text"]
            if action == "added":
                if text or slot in self.open_parts or slot in self.fragments:
                    return False
                self.open_parts.add(slot)
                return True
            if slot not in self.open_parts:
                return False
            self.open_parts.remove(slot)
            self.closed_parts.add(slot)
        else:
            key = "delta" if action == "delta" else "text"
            if (slot in self.closed_text or stem != ("response.reasoning_summary_text" if summary else "response." + text_kind)
                    or action not in ("delta","done") or extra - {key,"logprobs","obfuscation"}
                    or event.get("logprobs") or not isinstance(event[key],str)):
                return False
            text = event[key]
            if action == "done":
                self.closed_text.add(slot)
        parts = self.fragments.setdefault(slot,[])
        if action == "done" and parts:
            return "".join(parts) == text
        parts.append(text)
        return True


def _response(event, response_id):
    info = event["response"]
    if not isinstance(info, dict) or event.keys() - {"type", "response", "sequence_number", "response_id", "obfuscation"}:
        raise _Rejected("unexpected_response_fields")
    if "id" in info:
        identity = _identity(info["id"], "invalid_response_id")
        if response_id is not None and response_id != identity:
            raise _Rejected("response_id_conflict")
        response_id = identity
    if "response_id" in event and (not info.get("id") or event["response_id"] != response_id):
        raise _Rejected("response_id_conflict")
    if info.get("error") is not None or info.get("incomplete_details") is not None:
        raise _Rejected("incomplete_response")
    if (info.keys() & {"call_id", "item_id", "response_id"}
            or any(info.get(k) is not None for k in ("output_text", "content", "item", "delta", "message", "refusal"))
            or isinstance(info.get("text"), str) or not isinstance(info.get("output", []), list)):
        raise _Rejected("unexpected_response_fields")
    return response_id


def _selection(body):
    result = response_id = None
    slots, finished = {}, []
    created = implicit = fragmented = False
    operations = 0
    for event in strict_events(body):
        if result is not None:
            raise _Rejected("trailing_event")
        kind = event.get("type")
        if not isinstance(kind, str):
            raise _Rejected("invalid_event_type")
        if event.get("obfuscation") is not None and not isinstance(event["obfuscation"], str):
            raise _Rejected("invalid_metadata")
        if kind in ("error", "response.failed", "response.cancelled", "response.incomplete"):
            raise _Rejected("incomplete_response")
        if "response" in event:
            if kind == "response.created" and (created or response_id):
                raise _Rejected("repeated_response")
            response_id = _response(event, response_id)
            info = event["response"]
            if kind == "response.completed":
                if not info.get("id") or info.get("status") != "completed":
                    raise _Rejected("incomplete_response")
                if not operations:
                    raise _Rejected("missing_call")
                if len(finished) != len(slots) or len(info.get("output", [])) != len(finished):
                    raise _Rejected("incomplete_output")
                # Atomic done events have native arrival order. Multiple
                # fragmented slots need explicit indices throughout.
                if len(finished) > 1 and implicit and fragmented:
                    raise _Rejected("ambiguous_index")
                for slot, item in zip(finished, info["output"]):
                    slot.confirm(item)
                result = info
            elif (kind not in ("response.created", "response.queued", "response.in_progress") or info.get("output")
                  or slots or info.get("status") not in (None, "queued", "in_progress")):
                raise _Rejected("unexpected_response")
            created |= kind == "response.created"
            continue

        if "response_id" in event:
            identity = _identity(event["response_id"], "invalid_response_id")
            if response_id is not None and response_id != identity:
                raise _Rejected("response_id_conflict")
            response_id = identity
        index = event.get("output_index", len(finished))
        if type(index) is not int or index < 0:
            raise _Rejected("invalid_output_index")
        implicit |= "output_index" not in event
        fragmented |= kind != "response.output_item.done"
        if index not in slots:
            item = event.get("item")
            item_type = item.get("type") if isinstance(item, dict) else None
            if not operations and item_type in ("message", "reasoning") and index == len(finished):
                slots[index] = _Progress(item_type)
            else:
                slots[index] = _Call()
                operations += 1
        slot = slots[index]
        if isinstance(slot, _Progress):
            if operations or not slot.observe(event):
                raise _Rejected("invalid_progress")
        else:
            slot.observe(event)
        if slot.done is not None:
            # Codex dispatches item.done in arrival order, including when
            # argument deltas for several calls were interleaved.
            if index != len(finished):
                raise _Rejected("output_order_conflict")
            finished.append(slot)
    if result is None:
        raise _Rejected("missing_terminal")
    return result, finished, operations


def rejection_reason(body, req, *, batch=None):
    """Empty only for a complete, withheld native selection.

    The relay owns release, admission and one-use accounting. It supplies the
    current turn's history in input, including any prior tool outputs. Never
    guess a turn boundary from user text, a call ID or an SSE event.
    """
    if not isinstance(req, dict) or req.get("stream") is not True:
        return "not_streaming"
    if not isinstance(req.get("input"), list):
        return "invalid_history"
    if not isinstance(body, bytes) or not getattr(body, "frames", None):
        return "missing_frames"
    if not body.endswith((b"\n\n", b"\r\n\r\n")):
        return "incomplete_framing"
    try:
        info, finished, operations = _selection(body)
        # A policy denial may occur on any item, before grouping. In that
        # case only the attested stream determines how many calls were refused.
        if batch is not None and (operations > 1) is not batch:
            return "batch_mismatch"
        upstream = {info["id"]}
        for slot in finished:
            identities = (slot.call_id, slot.item_id) if isinstance(slot, _Call) else (slot.item_id,)
            for identity in identities:
                if identity is None:
                    continue
                if identity in upstream:
                    return "duplicate_identity"
                upstream.add(identity)
        for item in req["input"]:
            if not isinstance(item, dict):
                return "invalid_history"
            for key in ("call_id", "id", "item_id", "response_id"):
                previous = item.get(key)
                if previous is not None and not isinstance(previous, str):
                    return "invalid_history"
                if previous in upstream:
                    return "history_conflict"
        usage = info.get("usage")
        if usage is not None:
            if not isinstance(usage, dict):
                return "invalid_usage"
            for key in ("input_tokens", "output_tokens", "total_tokens"):
                if key in usage and (type(usage[key]) is not int or usage[key] < 0):
                    return "invalid_usage"
            for field, part, total in (("input_tokens_details","cached_tokens","input_tokens"),
                                       ("output_tokens_details","reasoning_tokens","output_tokens")):
                details = usage.get(field)
                if details is None:
                    continue
                if not isinstance(details,dict) or part in details and (
                        type(details[part]) is not int or not 0 <= details[part] <= usage.get(total,-1)):
                    return "invalid_usage"
        return ""
    except _Rejected as exc:
        return exc.args[0]
    except (AttributeError, IndexError, KeyError, RecursionError, TypeError, ValueError, OverflowError):
        return "malformed_stream"


def eligible(body, req, *, batch):
    return not rejection_reason(body, req, batch=batch)
