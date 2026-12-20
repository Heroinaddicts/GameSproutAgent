"""Join native calls to ToolRunModule's terminal records, without scanning the store."""
from collections import deque
import hashlib
import json
import os
from pathlib import Path
import re
import stat


_HEADER = re.compile(r"^Wall time: [0-9]+(?:\.[0-9]+)? seconds\r?\nOutput:(?:\r?\n)?")
_MAX_BYTES = 512 * 1024


def _digest(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def _canonical(value):
    # JSON comparisons must not equate true with 1 or false with 0.
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def _object(pairs):
    value = dict(pairs)
    if len(value) != len(pairs):
        raise ValueError("ambiguous JSON")
    return value


def _invalid_number(_):
    raise ValueError("not a JSON number")


def _load(text):
    if not isinstance(text, str) or len(text) > _MAX_BYTES:
        raise ValueError("invalid body")
    return json.loads(text, object_pairs_hook=_object, parse_constant=_invalid_number)


def _name(call):
    namespace, name = call.get("namespace"), call.get("name")
    if namespace not in (None,"") or not isinstance(name,str):
        return None
    if re.fullmatch(r"[a-zA-Z][a-zA-Z0-9_]{0,127}", name) and not name.startswith("mcp__"):
        return name


def _payload(output):
    # Codex inserts a duration either as a separate text item or as a prefix.
    if isinstance(output, list):
        if len(output) not in (1, 2) or not all(
                isinstance(p, dict) and p.get("type") in ("input_text", "output_text", "text")
                and isinstance(p.get("text"), str) for p in output):
            return None
        if len(output) == 2:
            return output[-1]["text"] if _HEADER.fullmatch(output[0]["text"]) else None
        output = output[0]["text"]
    if isinstance(output, str) and len(output) <= _MAX_BYTES:
        return _HEADER.sub("", output, count=1)


def _file(path):
    info = path.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_size > _MAX_BYTES
            or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise ValueError("invalid host record")
    with path.open("rb") as source:
        data = source.read(_MAX_BYTES + 1)
    if len(data) > _MAX_BYTES:
        raise ValueError("oversized host record")
    return _load(data.decode("utf-8-sig")), info.st_mtime_ns // 1_000_000


def _local_dir(root, *parts):
    path = root
    for part in parts:
        path /= part
        info = path.lstat()
        if (not stat.S_ISDIR(info.st_mode)
                or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
            raise ValueError("invalid host directory")
    return path


def path_key(value):
    """Compare host identities only. Leave extended paths intact for every actual open."""
    path = os.fspath(value)
    if not isinstance(path, str) or not path or "\0" in path:
        raise ValueError("invalid host path")
    if os.name == "nt":
        path = os.path.normcase(path)
        if path.startswith("\\\\?\\unc\\"):
            path = "\\\\" + path[8:]
        elif path.startswith("\\\\?\\"):
            if not re.match(r"^[a-z]:\\", path[4:]):
                raise ValueError("unsupported Windows namespace")
            path = path[4:]
        if path.startswith("\\\\") and not re.match(r"^\\\\[^\\?.]+[^\\]*\\[^\\]+", path):
            raise ValueError("invalid UNC identity")
        for part in path.split("\\"):
            if part.endswith((".", " ")) or "?" in part:
                raise ValueError("ambiguous host path")
    return os.path.normcase(os.path.normpath(path))


def bind_workspace(root, project, actor, ticket):
    """Mirror ToolRunModule::captureWorkspace and ticket_context.tool_progress."""
    number = ticket.get("number")
    if type(number) is not int or number <= 0:
        return None
    try:
        directory = _local_dir(root, "workspaces", _digest(project), "tickets", str(number))
        identity, _ = _file(directory / "identity.json")
    except (OSError, ValueError, TypeError, RecursionError):
        return None
    if (not isinstance(identity, dict) or type(identity.get("number")) is not int
            or "group" in identity or os.path.lexists(directory / "imports.json")
            or not isinstance(identity.get("projectRoot"), str) or not os.path.isabs(identity["projectRoot"])
            or (identity.get("actorId"), identity.get("projectId"), identity["number"]) != (actor, project, number)
            or not isinstance(identity.get("workspaceId"), str) or not identity["workspaceId"]
            or ticket.get("workspace_id", identity["workspaceId"]) != identity["workspaceId"]):
        return None
    try:
        cwd = path_key(identity["projectRoot"])
        # DispatchWorkspace keeps real projects outside the entire ticket
        # store. A renamed baseline or private copy cannot become a project.
        if Path(cwd).is_relative_to(path_key(directory.parents[1])):
            return None
        return dict(ticket, workspace_id=identity["workspaceId"], directory=path_key(directory), cwd=cwd)
    except (ValueError, TypeError):
        return None


def _bound_ticket(row, ticket, session):
    if "importsVersion" in row:
        return False
    if ticket is None:
        return not any(k in row for k in ("ticketNumber", "ticketRevision", "workspaceId", "ticketDirectory"))
    for source, target in (("number","ticketNumber"),("revision","ticketRevision")):
        n = ticket.get(source)
        if type(n) is not int or n < 1 or type(row.get(target)) is not int or row[target] != n:
            return False
    latest = ticket.get("latest_revision", ticket["revision"])
    return (type(latest) is int and latest == ticket["revision"]
            and ticket.get("kind", "execute") == "execute"
            and ticket.get("phase", "running") in ("running","starting")
            and ticket.get("responder", session) == session
            and ("workspace_id" not in ticket or row.get("workspaceId") == ticket["workspace_id"])
            and ("directory" not in ticket or path_key(row.get("ticketDirectory", "")) == ticket["directory"])
            and ("cwd" not in ticket or path_key(row.get("cwd", "")) == ticket["cwd"]))


def _consistent(data, ok):
    return (data.get("ok", ok) is ok and data.get("success", ok) is ok
            and data.get("isError", not ok) is (not ok) and data.get("is_error", not ok) is (not ok)
            and not (ok and data.get("error"))
            and ("exit_code" not in data or type(data["exit_code"]) is int and (data["exit_code"] == 0) == ok))


def invocation(call):
    """One request only. A new call ID or progress caption does not change the operation."""
    if not isinstance(call, dict) or call.get("type") != "function_call":
        return None
    try:
        args = _load(call.get("arguments"))
        if isinstance(args, dict):
            args.pop("public_note", None)
            return _digest(_canonical([_name(call), args]))
    except (ValueError, TypeError, RecursionError, OverflowError):
        pass  # The regular tool validator owns malformed inputs.
    return None


def _evidence(directory, session, thread, turn, key, call, receipt, ticket):
    name = _name(call)
    if not name:
        return None
    for item in (call, receipt):
        meta = item.get("internal_chat_message_metadata_passthrough", {})
        if (not isinstance(meta, dict) or meta.get("turn_id", turn) != turn
                or meta.get("thread_id", thread) != thread or item.get("status") not in (None,"completed")):
            return None
    if ("name" in receipt and _name(receipt) != name
            or receipt.get("namespace") not in (None, "")):
        return None
    path = directory / (_digest("\0".join((thread, turn, key))) + ".json")
    row, stamp = _file(path)
    if (not isinstance(row, dict) or row.get("status") not in ("completed","failed")
            or tuple(row.get(k) for k in ("session","thread","turn","id","name")) != (session,thread,turn,key,name)):
        return None
    if not _bound_ticket(row, ticket, session):
        return None

    # Only compare transformations performed by CodexAdapterModule. Never guess
    # from partial contents, e.g. the last section of a merged document.
    args = _load(call.get("arguments"))
    if not isinstance(args, dict) or not isinstance(row.get("args"), dict):
        return None
    args.pop("public_note", None)
    if name == "run_project_command":
        args.pop("root", None)
    if name == "ticket_build" and row["args"].get("fresh") is True and type(args.get("fresh", False)) is bool:
        args["fresh"] = True
    if name == "export_command" and isinstance(args.get("path"), str) and not args["path"].startswith("@output/"):
        args["path"] = "@output/" + args["path"]
    if _canonical(args) != _canonical(row["args"]):
        return None
    text, visible = row.get("output"), _payload(receipt.get("output"))
    if not isinstance(text, str) or not text.strip() or not isinstance(visible, str):
        return None
    body = _load(text) if text.lstrip().startswith("{") else {}
    if not isinstance(body, dict) or (visible != text and (not body or _canonical(_load(visible)) != _canonical(body))):
        return None
    ok = row["status"] == "completed"
    if (not all(_consistent(item, ok) for item in (call, receipt, row, body))
            or body.get("status") in ("pending","running","unknown","cancelled","interrupted")
            or body.get("status") == ("failed" if ok else "completed")):
        return None
    exit_header = re.match(r"exit_code=(-?\d+)\r?\n", text)
    if exit_header and (int(exit_header[1]) == 0) != ok:
        return None
    started = row.get("startedMs", stamp)
    if type(started) is not int or started <= 0:
        return None
    target = [row.get(k) for k in ("cwd","outputDirectory","ticketNumber","ticketRevision","workspaceId")]
    if target[0]:
        target[0] = path_key(target[0])
    effective = row.get("effectiveReadControls", {})
    if not isinstance(effective, dict) or any(type(n) is not int or n < 1 for n in effective.values()):
        return None
    page = row.get("readPageEvidence")
    if page is not None:
        # This is a private executor result. Never infer a page limit from a
        # message, a requested quantity or the length of a visible excerpt.
        if (not ok or not isinstance(page,dict) or set(page) != {"version","requested","returned","outcome"}
                or not isinstance(page["version"],str) or not re.fullmatch("[0-9a-f]{64}",page["version"])
                or type(page["requested"]) is not int or type(page["returned"]) is not int
                or not 0 < page["returned"] <= page["requested"]
                or list(effective.values()) != [page["requested"]]
                or page["outcome"] != ("output_limit" if page["returned"] < page["requested"] else "page_limit")):
            return None
    proof = _digest(_canonical([session,thread,turn,key,name,args,effective,page,ok,started,target,_digest(text)]))
    return dict(id=key, name=name, args=args, effective=effective, page=page, ok=ok, invocation=None if ok else invocation(call),
                proof=proof, started=started,
                target=_digest(_canonical(target)), cwd=row.get("cwd"))


def recent(root, session, thread, turn, items, ticket=None, *, require_latest=False):
    """Read at most twelve records. Ambiguity or a damaged file discards evidence only."""
    if (not isinstance(items, list) or ticket is not None and not isinstance(ticket, dict)
            or not all(isinstance(v, str) and v and "\0" not in v for v in (session, thread, turn))):
        return None if require_latest else []
    pairs, order, positions = {}, deque(maxlen=12), {}
    last = None
    for index, item in enumerate(items):
        if not isinstance(item, dict):
            return None if require_latest else []
        kind, key = item.get("type"), item.get("call_id")
        if (item.get("role") == "user" or kind in ("compaction", "context_compaction")
                or kind == "function_call_output" and not key and item.get("name") == "gamesprout_collaboration_event"):
            pairs.clear()
            order.clear()
            positions.clear()
            last = None
            continue
        if kind in ("function_call", "function_call_output", "custom_tool_call", "custom_tool_call_output"):
            last = index
        if not isinstance(key, str) or not key or "\0" in key or len(key) > 512:
            continue
        if kind == "function_call" and key not in pairs:
            pairs[key] = [item]
            positions[key] = [index]
            order.append(key)
        elif kind == "function_call_output" and len(pairs.get(key, ())) == 1:
            pairs[key].append(item)
            positions[key].append(index)
        else:
            pairs[key] = []  # duplicate, out of order or another call type
    result = []
    previous = None
    for key in order:
        prior, previous = previous, key
        if len(pairs[key]) != 2:
            continue
        try:
            directory = _local_dir(root, "project-tool-runs", _digest(session))
            proof = _evidence(directory, session, thread, turn, key, *pairs[key], ticket)
        except (OSError, ValueError, TypeError, RecursionError, OverflowError):
            continue
        if proof:
            proof["latest"] = positions[key][1] == last
            if (prior and result and result[-1]["id"] == prior and positions[prior][1] < positions[key][0]
                    and not any(x.get("type") in ("function_call","function_call_output","custom_tool_call",
                                                  "custom_tool_call_output")
                                for x in items[positions[prior][1]+1:positions[key][0]])):
                proof["after"] = result[-1]["proof"]
            result.append(proof)
    if require_latest and last is not None and (not result or not result[-1]["latest"]):
        return None
    return result
