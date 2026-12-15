"""Construct a smaller upstream view of completed, ordinary turns. Never edit the rollout."""
from bisect import bisect_right
from collections import Counter
import hashlib
import json
from pathlib import PurePosixPath, PureWindowsPath
import re


_NAMESPACE = "mcp__gamesprout_project"
_READS = {"rea_inspect": "items", "read_file": "lines", "search_text": "matches", "list_directory": "entries"}
_HISTORY_BYTES = 48 * 1024
_PREVIEW_BYTES = 1536
_TASK_ROW_BYTES = _HISTORY_BYTES // 2
_MAX_EDITIONS = 8
_OUTPUT_HEADER = re.compile(r"^Wall time: [0-9]+(?:\.[0-9]+)? seconds\r?\nOutput:\s*")


def _encode(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode()


def _parts(value):
    if isinstance(value, str):
        return [value]
    if isinstance(value, list) and all(isinstance(p, dict) and p.get("type") in
                                       ("input_text", "output_text", "text") and
                                       isinstance(p.get("text"), str) for p in value):
        return [p["text"] for p in value]
    raise ValueError("non-text content")


def _turn_id(item):
    return (item.get("internal_chat_message_metadata_passthrough") or {}).get("turn_id")


def _request_turn(req):
    metadata = (req.get("client_metadata") or {}).get("x-codex-turn-metadata", "{}")
    return json.loads(metadata) if isinstance(metadata, str) else metadata


def _task(item):
    if item.get("role") != "user":
        return False
    kinds = (item.get("internal_chat_message_metadata_passthrough") or {}).get("content_item_kinds")
    if kinds:
        return any(k.startswith("user.") for k in kinds)
    wrappers = ("<agent_runtime_context>", "<environment_context>", "# AGENTS.md instructions for ",
                "<turn_aborted>", "AgentApp work order event (host data):", "AgentApp collaboration_inbox receipt")
    return any(p.strip() and not p.lstrip().startswith(wrappers) for p in _parts(item["content"]))


def _project_tool(item):
    namespace, name = item.get("namespace"), item["name"]
    if namespace not in (None, "", "functions", _NAMESPACE):
        return None
    for separator in ("__", "::"):
        if name.startswith(_NAMESPACE + separator):
            return name.removeprefix(_NAMESPACE + separator)
    return name if namespace == _NAMESPACE else None


def _history(items, turn, minimum_tasks=2, project=None):
    """Locate real user boundaries and closed tool pairs. Never split a batch at a user boundary."""
    seen, pending, tasks, pairs = set(), {}, [], []
    thread = turn.get("thread_id")
    for i, item in enumerate(items):
        origin = item.get("internal_chat_message_metadata_passthrough") or {}
        thread = thread or origin.get("thread_id")
        project = project or origin.get("project_id")
        if origin.get("thread_id", thread) != thread or origin.get("project_id", project) != project:
            return None
        kind = item.get("type", "message")
        if (item.get("status") not in (None, "completed") or item.get("encrypted_content")
                or item.get("attachments") or item.get("encrypted_function_args")):
            return None
        if kind in ("message", "agent_message"):
            if item.get("role") not in ("assistant", "developer", "system", "user"):
                return None
            _parts(item["content"])
            if _task(item):
                if pending:
                    return None
                tasks.append(i)
        elif kind == "function_call":
            key = item["call_id"]
            if not isinstance(key, str) or not key or key in seen:
                return None
            seen.add(key)
            pending[key] = i
        elif kind == "function_call_output":
            call = pending.pop(item["call_id"])
            _parts(item["output"])
            if _turn_id(item) and _turn_id(items[call]) and _turn_id(item) != _turn_id(items[call]):
                return None
            pairs.append((call, i, _project_tool(items[call])))
        elif kind != "reasoning":
            return None
    if pending or len(tasks) < minimum_tasks:
        return None
    current = tasks[-1]
    origin = _turn_id(items[current])
    if turn.get("turn_id") and origin and origin != turn["turn_id"]:
        return None
    # Several user items can belong to a single live turn. Keep that whole turn verbatim.
    active = turn.get("turn_id") or origin
    if active:
        current = next((i for i, it in enumerate(items) if _turn_id(it) == active), current)
    if any(call < current <= result for call, result, _ in pairs):
        return None
    return [t for t in tasks if t < current], [pair for pair in pairs if pair[1] < current], tasks[-1]


def _payload(item):
    # Native MCP emits an optional elapsed-time text part followed by the structured receipt.
    parts = _parts(item["output"])
    if not 1 <= len(parts) <= 2 or (len(parts) == 2 and not _OUTPUT_HEADER.fullmatch(parts[0])):
        return ""
    return _OUTPUT_HEADER.sub("", parts[-1], count=1)


def _receipt(item):
    text = _payload(item)
    if not text.startswith("{"):
        return None
    try:
        body = json.loads(text)
    except ValueError:
        return None
    return body if isinstance(body, dict) and body.get("ok") is True and not body.get("error") else None


def _native_read(item, path):
    # ProjectReadTools emits text to MCP. Its JSON details are only stored locally.
    text = _payload(item)
    version, _, data = text.partition("\n")
    if (not isinstance(path, str) or not path or not re.fullmatch(r"version=[0-9a-f]{64}", version)
            or not data.startswith(path + ":")):
        return None
    return {"path": path, "version": version[8:], "numbered_lines": data.splitlines()}


def _staged(body, path, n):
    return (body and body.get("staged") is True and body.get("path") == path
            and type(body.get("part")) is int and body["part"] == n
            and type(body.get("next_part")) is int and body["next_part"] == n + 1)


def _draft_prefix(items, pairs, draft):
    """Identify the unbroken set of staged calls for the host's current draft."""
    next_part = draft["next_part"]
    if type(next_part) is not int or not 2 <= next_part <= 64 or len(pairs) < next_part - 1:
        return None
    prefix = pairs[-(next_part - 1):]
    chunks = []
    for n, (start, end, tool) in enumerate(prefix, 1):
        if tool != "create_file" or not _staged(_receipt(items[end]), draft["path"], n):
            return None
        args = json.loads(items[start]["arguments"])
        if (args.get("path") != draft["path"] or args.get("root") or not args.get("content")
                or type(args.get("part")) is not int or args["part"] != n or args.get("final") is not False):
            return None
        chunks.append(args["content"])
    text = "".join(chunks).encode("utf-16-le")
    # OutputDraftStore::progress retains up to 256 UTF-16 units, skipping a split surrogate.
    if (type(draft["utf16_units"]) is not int or len(text) != 2 * draft["utf16_units"]
            or draft["tail"] != text[-512:].decode("utf-16-le", errors="ignore")):
        return None
    return prefix


def _publication(items, writes, directory):
    """Verify the last complete, single-file publication using host receipts, never arbitrary paths."""
    call, result, _ = writes[-1]
    args = json.loads(items[call]["arguments"])
    body = _receipt(items[result])
    path = args["path"]
    name = path.removeprefix("@output/")
    if (not body or body.get("status") != "added" or body.get("path") != path or body.get("staged")
            or name in ("", ".", "..", path) or any(ch in name for ch in "/\\:\0") or args.get("root")):
        return None
    cls = PurePosixPath if directory.startswith("/") else PureWindowsPath
    root = cls(directory)
    if not root.is_absolute() or ".." in root.parts or cls(body["output_path"]) != root / name:
        return None
    count = args.get("part", 1)
    if type(count) is not int or not 1 <= count <= min(len(writes), 64):
        return None
    digest = hashlib.sha256()
    for n, (start, end, _) in enumerate(writes[-count:], 1):
        chunk = json.loads(items[start]["arguments"])
        content = chunk.get("content")
        if (chunk.get("path") != path or chunk.get("root") or not isinstance(content, str)
                or not content or "\0" in content):
            return None
        if count > 1 or "part" in chunk or "final" in chunk:
            if type(chunk.get("part")) is not int or chunk["part"] != n or chunk.get("final") is not (n == count):
                return None
        if n < count and not _staged(_receipt(items[end]), path, n):
            return None
        digest.update(content.encode())
    if digest.hexdigest() != body.get("version"):
        return None
    return writes[-count][0], name


def _document(items, tasks, pairs, current, directory, sources):
    writes = [pair for pair in pairs if pair[2] == "create_file"]
    if not writes:
        return None
    published = _publication(items, writes, directory)
    if not published:
        return None
    call, name = published
    start = max((i for i in tasks if i < call), default=None)
    # A resumed document can span user turns. A complete numbered chain,
    # staged receipts and the final digest are required before considering it.
    after = [i for i in tasks if i > writes[-1][1]]
    if (start is None or (sources and name != sources[-1])
            or not sources and any(call < i < writes[-1][1] for i in tasks)):
        return None
    # Only host-linked, verified publications may span unanswered messages.
    # Preserve all of those messages, regardless of their text or count.
    if sources and (pairs[-1] != writes[-1] or (after and any(
            it.get("role") == "assistant" or it.get("type") == "agent_message"
            for it in items[after[0]+1:current]))):
        return None
    earlier, later = set(), set()
    removed = set()
    for source, result, tool in pairs:
        if source < start:
            continue
        if tool == "create_file" and source >= call:
            continue
        if tool not in _READS or source < call <= result:
            return None
        args = json.loads(items[source]["arguments"])
        receipt = _receipt(items[result])
        path = args.get("path")
        if not receipt and tool == "read_file":
            receipt = _native_read(items[result], path)
        if source < call:
            # Keep errors, unknown receipts and mixed-purpose turns on the ordinary budget path.
            if not receipt or receipt.get("path") != path:
                return None
            removed.update((source, result))
        if receipt and path and receipt.get("path") == path and path not in (".", "/"):
            (earlier if source < call else later).add((args.get("root"), path))
    if sources:
        # Validate each claimed source in order. Beyond the host's chain,
        # an earlier report still requires a citation or overlapping reads.
        report = _document(items, [i for i in tasks if i < start],
                           [pair for pair in pairs if pair[1] < start],
                           start, directory, sources[:-1])
        if report or len(sources) > 1:
            return report
    elif not earlier.intersection(later) and not any(
            name in part for i in after + [current] for part in _parts(items[i]["content"])):
        return None
    # Only preview old analysis when no unlinked publication precedes this
    # document. Crossing that boundary could truncate an unrelated task.
    preview = (_previews(items, [i for i in tasks if i <= start], pairs)
               if sources and writes[0][0] == call else None)
    if not removed:
        return preview
    source_items, preview_count = preview or (items, 0)
    # The verified document stays in its original tool call at its original priority.
    # Keep the assistant batch that published it, all instructions and all subsequent data.
    last = max(removed)
    return [item for i, item in enumerate(source_items)
            if i not in removed and not (start < i < last and item.get("type") == "reasoning")], len(removed) // 2 + preview_count


def _previews(items, tasks, pairs):
    """Only old read-only results. Leave the most recent prior task and current turn untouched."""
    if len(tasks) < 2:
        return None
    recent = tasks[-1]
    active = _turn_id(items[recent])
    if active:
        recent = next(i for i, item in enumerate(items) if _turn_id(item) == active)
    reads = [(call, end, _READS[tool], bisect_right(tasks, call)) for call, end, tool in pairs
             if tasks[0] < call <= end < recent and tool in _READS]
    if sum(len(_encode(items[end]["output"])) for _, end, _, _ in reads) < _HISTORY_BYTES:
        return None
    # Many small pages can outweigh one large result. Divide the row allowance
    # within each closed task, never across the growing conversation. Count the
    # same pairs after projection so a second pass cannot shrink them again.
    pages = Counter(task for _, _, _, task in reads)
    projected = list(items)
    count = 0
    for call, end, field, task in reads:
        original = items[end]
        path = json.loads(items[call]["arguments"]).get("path")
        body = _receipt(original)
        if not body and field == "lines":
            body = _native_read(original, path)
            field = "numbered_lines"
        if (not body or not isinstance(path, str) or not path or path != body.get("path")
                or not isinstance(body.get(field), list) or "omitted_records" in body):
            continue
        rows = body[field]
        remaining = min(_PREVIEW_BYTES, max(128, _TASK_ROW_BYTES // pages[task]))
        if not rows or len(_encode(rows)) <= remaining:
            continue
        visible = []
        for row in rows:
            size = len(_encode(row)) + 1
            # Retain a first record if it fits the regular single-page cap.
            if size > remaining and (visible or size > _PREVIEW_BYTES):
                break
            visible.append(row)
            remaining -= size
        if len(visible) == len(rows):
            continue
        # A previous end-of-file cursor no longer describes this partial page.
        body.pop("next_line", None)
        body.pop("next_offset", None)
        body.update({field: visible, "omitted_records": len(rows) - len(visible), "truncated": True,
                     "history_preview": "Partial history only. Read the source again if exact evidence is needed."})
        text = _encode(body).decode()
        output = original["output"]
        if isinstance(output, list):
            text = output[:-1] + [{**output[-1], "text": text}]
        if len(_encode(text)) >= len(_encode(output)):
            continue
        projected[end] = {**original, "output": text}
        count += 1
    return (projected, count) if count else None


def project_request(req, context):
    """Replace only req['input'] when a safe smaller view exists. Metrics never include content."""
    items = req.get("input")
    if (not isinstance(items, list) or req.get("previous_response_id") or req.get("conversation")
            or context.get("agent_role") not in ("project_lead", "component_lead")
            or not context.get("agent_id") or context["agent_id"] != context.get("session_id")
            or any(context.get(k) for k in ("isolated_work_order", "isolated_executor", "session_work",
                                            "dispatch_only", "opening_work_inbox", "work_state"))):
        return {}
    try:
        turn = _request_turn(req)
        if turn.get("request_kind") not in (None, "turn") or turn.get("thread_source") == "thread_title":
            return {}
        history = _history(items, turn, project=context.get("project_id"))
        if not history:
            return {}
        tasks, pairs, current = history
        if context.get("output_parts_required") is True:
            if not all(context.get(k) is True for k in ("output_only", "output_parts", "output_writable")):
                return {}
            host_bound = context.get("output_host_bound") is True
            sources = context.get("output_document_sources", [])
            if (not isinstance(sources, list) or len(sources) > _MAX_EDITIONS
                    or any(not isinstance(name, str) or not name for name in sources)
                    or (sources and not host_bound)
                    or (context.get("output_document_revision") is True and not sources)):
                return {}
            if context.get("output_draft"):
                # A continuation belongs to the task that started the draft. Keep
                # its entire history; search for prior publications only before it.
                prefix = _draft_prefix(items, pairs, context["output_draft"])
                if not prefix:
                    return {}
                current = max(i for i in tasks if i < prefix[0][0])
                tasks = [i for i in tasks if i < current]
                pairs = [p for p in pairs if p[1] < current]
            projection = _document(items, tasks, pairs, current, context["output_directory"], sources)
            mode = "document"
        else:
            projection = _previews(items, tasks, pairs)
            mode = "history"
        if not projection:
            return {}
        result, count = projection
        before, after = len(_encode(items)), len(_encode(result))
    except (TypeError, ValueError, AttributeError, KeyError, IndexError, RecursionError):
        # Unknown upstream formats must follow the existing counting / admission path unchanged.
        return {}
    if after >= before:
        return {}
    req["input"] = result
    return {"mode": mode, "beforeBytes": before, "afterBytes": after, "beforeItems": len(items),
            "afterItems": len(result), "evidencePairs": count}


def confirmed_path(req, context):
    """Only a verified publication ending this turn can answer a path-only request."""
    items = req.get("input")
    if (context.get("output_path_only") is not True or not context.get("task_id") or not isinstance(items, list)
            or not items or req.get("conversation") or req.get("previous_response_id")):
        return None
    try:
        turn = _request_turn(req)
        if (turn.get("request_kind") not in (None, "turn") or turn.get("thread_source") == "thread_title"
                or items[-1].get("type") != "function_call_output"):
            return None
        start = max(i for i, item in enumerate(items) if item.get("role") == "user")
        # Reasoning envelopes can be opaque and contain no publication evidence.
        tail = [it for it in items[start:] if it.get("type") != "reasoning"]
        active = turn.get("turn_id") or _turn_id(tail[0])
        if not _history(tail, turn, 1) or (active and any(_turn_id(it) not in (None, active) for it in tail)):
            return None
        draft = context.get("output_draft")
        if draft:
            # A local checkpoint by itself is not proof of publication. Recover
            # only the matching prior calls for complete sequence + digest checks.
            prior = _history(items, turn, 1)
            prefix = prior and _draft_prefix(items, prior[1], draft)
            if not prefix:
                return None
            tail = [items[k] for i, j, _ in prefix for k in (i, j)] + tail
        writes = []
        for i, it in enumerate(tail):
            if it.get("type") == "function_call" and _project_tool(it) == "create_file":
                receipt = tail[i+1]
                if (receipt.get("type") != "function_call_output" or receipt["call_id"] != it["call_id"]
                        or json.loads(it["arguments"]).get("part") != len(writes) + 1):
                    return None
                writes.append((i, i+1, "create_file"))
        if not writes or writes[-1][1] != len(tail)-1:
            return None
        published = _publication(tail, writes, context["output_directory"])
        if not published or published[0] != writes[0][0] or context.get("output_filename", published[1]) != published[1]:
            return None
        path = _receipt(tail[-1])["output_path"]
        if not any(ord(ch) < 32 or ch == "`" for ch in path):
            return path
    except (TypeError, ValueError, KeyError, IndexError, AttributeError, RecursionError):
        pass
    return None
