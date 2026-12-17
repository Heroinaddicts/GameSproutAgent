"""Strict eligibility of an unreleased native correction. No generated tool or SSE."""
import json
import re


HEADER = "X-GameSprout-Correction"
_ID = re.compile(r"[A-Za-z0-9_-]{1,128}")


def _unique(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("ambiguous object")
    return obj


def invalid_constant(_):
    raise ValueError("invalid constant")


def _object(text):
    value = json.loads(text, object_pairs_hook=_unique, parse_constant=invalid_constant)
    if not isinstance(value, dict):
        raise ValueError("expected object")
    return value


def _events(body):
    # Strict subset of SSE. Ambiguous framing is never a reason to recover.
    ended = False
    sequence = None
    numbered = None
    for lines, event in body.frames:
        kind = None
        for raw in lines:
            line = raw.removesuffix(b"\n").removesuffix(b"\r")
            if b"\r" in line:
                raise ValueError("ambiguous line ending")
            if line.startswith(b"event:") and kind is None:
                kind = line[6:].strip().decode("ascii")
            elif line and not line.startswith((b":", b"data:")):
                raise ValueError("unknown frame")
        if event is None and kind is None:
            continue
        if ended:
            raise ValueError("trailing frames")
        if event == b"[DONE]" and kind is None:
            ended = True
            continue
        if not isinstance(event, dict) or kind is not None and event.get("type") != kind:
            raise ValueError("conflicting event")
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

    def observe(self, event):
        kind = event["type"]
        if self.done is not None:
            return False
        if kind in ("response.function_call_arguments.delta", "response.function_call_arguments.done"):
            if ("item" in event or not self.added or self.arguments is not None
                    or not self.added.get("id") or self.added["id"] != event["item_id"]):
                return False
            delta = kind.endswith(".delta")
            field = "delta" if delta else "arguments"
            if (event.keys() - _FRAME_FIELDS - {field, "name", "namespace", "call_id", "obfuscation"}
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
        if (not isinstance(item,dict) or item.get("type") != "function_call"
                or item.keys() - _ITEM_FIELDS or item.get("namespace","") != ""
                or event.keys() - _FRAME_FIELDS - {"item","call_id"}
                or "item_id" in event and event["item_id"] != item["id"]
                or "call_id" in event and event["call_id"] != item["call_id"]
                or "id" in item and not _ID.fullmatch(item["id"])
                or not _ID.fullmatch(item["call_id"])
                or not isinstance(item.get("name"),str) or not item["name"].strip()):
            return False
        if kind == "response.output_item.added":
            if self.added or item.get("arguments") not in (None, "") or item.get("status") not in (None, "in_progress"):
                return False
            self.added = item
            return True
        text = item["arguments"]
        if (not isinstance(text, str)
                or item.get("status") != "completed"
                or self.added and any(self.added.get(k) != item.get(k) for k in _IDENTITY)
                or self.deltas and "".join(self.deltas) != text or self.arguments is not None and self.arguments != text
                or self.deltas and self.arguments is None):
            return False
        _object(text)
        self.done = item
        return True


class _Progress:
    """An unreleased assistant/analysis prefix. It can never count as an operation."""

    def __init__(self, kind):
        self.kind = kind
        self.added = self.done = None
        self.fragments = {}
        self.open_parts = set()
        self.closed_parts = set()
        self.closed_text = set()

    @staticmethod
    def part(part, text_kind):
        return (isinstance(part,dict) and part.get("type") == text_kind and isinstance(part.get("text"),str)
                and not part.keys() - {"type","text","annotations","logprobs"}
                and not part.get("annotations") and not part.get("logprobs"))

    def observe(self, event):
        if self.done:
            return False
        kind = event["type"]
        message = self.kind == "message"
        text_kind = "output_text" if message else "reasoning_text"
        if kind in ("response.output_item.added","response.output_item.done"):
            item = event["item"]
            if (event.keys() - _FRAME_FIELDS - {"item"} or item.get("type") != self.kind
                    or not _ID.fullmatch(item["id"]) or event.get("item_id",item["id"]) != item["id"]
                    or self.added and self.added["id"] != item["id"]):
                return False
            fields = {"role","phase"} if message else {"summary","encrypted_content"}
            if (item.keys() - {"id","type","status","content"} - fields
                    or message and (item.get("role") != "assistant" or item.get("phase") not in (None,"commentary"))
                    or item.get("encrypted_content") is not None and not isinstance(item["encrypted_content"],str)):
                return False
            for field, expected in (("content",text_kind), ("summary","summary_text")):
                parts = item.get(field,[])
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
        if not self.added or event.get("item_id",self.added["id"]) != self.added["id"]:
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


def _selection(body):
    result = response_id = None
    calls, finished = {}, []
    created = False
    indexed = implicit = fragmented = False
    operations = 0
    for event in _events(body):
        kind = event["type"]
        index = event.get("output_index", len(finished))
        if result is not None or event.get("error") or type(index) is not int or index < 0:
            return False
        if "response" in event:
            info = event["response"]
            identity = info.get("id")
            if (identity is None and (kind == "response.completed" or "id" in info)
                    or identity is not None and (not _ID.fullmatch(identity) or response_id and identity != response_id)
                    or kind == "response.created" and (created or response_id)
                    or event.keys() - {"type","response","sequence_number","response_id"}
                    or "response_id" in event and (not identity or event["response_id"] != identity)
                    or info.get("error") is not None or info.get("incomplete_details") is not None
                    or info.keys() & {"call_id","item_id","response_id","output_text","content","item","delta","message","refusal"}
                    or isinstance(info.get("text"),str) or not isinstance(info.get("output",[]),list)):
                return False
            created |= kind == "response.created"
            response_id = identity or response_id
            if kind == "response.completed":
                # A single slot is unambiguous. A stream with multiple slots
                # must index every event or consist only of ordered done items.
                if (not operations or len(finished) != len(calls)
                        or len(finished) > 1 and implicit and (indexed or fragmented)
                        or info.get("status") != "completed" or info.get("output") != finished):
                    return False
                result = info
            elif (kind not in ("response.created", "response.in_progress") or info.get("output")
                  or calls or info.get("status") not in (None, "in_progress")):
                return False
            continue
        indexed |= "output_index" in event
        implicit |= "output_index" not in event
        fragmented |= kind != "response.output_item.done"
        if "response_id" in event:
            if not _ID.fullmatch(event["response_id"]) or response_id and event["response_id"] != response_id:
                return False
            response_id = event["response_id"]
        if index not in calls:
            item_type = event.get("item",{}).get("type")
            if not operations and item_type in ("message","reasoning") and index == len(finished):
                calls[index] = _Progress(item_type)
            else:
                calls[index] = _Call()
                operations += 1
        call = calls[index]
        if (operations and isinstance(call,_Progress)) or not call.observe(event):
            return False
        if call.done is not None:
            # Codex dispatches item.done in arrival order. The terminal snapshot
            # must attest to that same order, even for interleaved deltas.
            if index != len(finished):
                return False
            finished.append(call.done)
    return result, operations


def eligible(body, req, *, batch):
    if (req.get("stream") is not True or not getattr(body,"frames",None)
            or not body.endswith((b"\n\n", b"\r\n\r\n"))
            or not isinstance(req.get("input"), list)):
        return False
    try:
        selection = _selection(body)
        if not selection:
            return False
        info, operations = selection
        if not info or (operations > 1) != batch:
            return False
        upstream = {info["id"]}
        for item in info["output"]:
            identities = [item["call_id"]] if item["type"] == "function_call" else []
            if "id" in item:
                identities.append(item["id"])
            for identity in identities:
                if not _ID.fullmatch(identity) or identity in upstream:
                    return False
                upstream.add(identity)
        if any(not isinstance(i, dict) or i.get("call_id") in upstream
               or i.get("id") in upstream for i in req["input"]):
            return False
        usage = info.get("usage")
        if usage is not None:
            if not isinstance(usage, dict):
                return False
            counts = {k: usage[k] for k in ("input_tokens", "output_tokens", "total_tokens") if k in usage}
            if any(type(n) is not int or n < 0 for n in counts.values()):
                return False
        return True
    except (AttributeError, IndexError, KeyError, RecursionError, TypeError, ValueError, OverflowError):
        return False
