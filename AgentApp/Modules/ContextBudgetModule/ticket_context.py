"""Project the host's durable work order and tool receipts into one agent's next inference."""
from collections import deque
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import re
import stat


DISCOVERY_TOOLS = {"ticket_find_files", "ticket_list_directory", "ticket_search_text", "ticket_read_file"}
EDIT_TOOLS = {"ticket_create_file", "ticket_apply_patch"}


def io_path(path):
    """Use Win32 extended-length names for host I/O, including descendants and UNC shares."""
    if os.name != "nt":
        return Path(path)
    name = os.path.abspath(path)
    if name.startswith("\\\\?\\"):
        return Path(name)
    if name.startswith("\\\\"):
        return Path("\\\\?\\UNC\\" + name[2:])
    return Path("\\\\?\\" + name)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def state_file(path):
    try:
        return json.loads(path.read_bytes())
    except FileNotFoundError:
        return {}


def build_diagnostics(body):
    """Select original numbered output lines. Preserve locations in long compiler/build logs."""
    output = body.get("output")
    if not isinstance(output, str) or not output:
        return {}
    lines = output.splitlines()
    if not lines:
        return {}
    # A location works for localized toolchains; severity words also cover linker and build-system errors.
    location = re.compile(r":\d+(?::\d+)?:|\(\d+(?:,\d+)?\)\s*:|\b(?:error|fatal|failed)\b", re.I)
    hits = [i for i,line in enumerate(lines) if location.search(line)]
    ordered = [*hits[:3], *hits[-2:], 0, len(lines)-1, len(lines)-2, *range(len(lines))]
    selected = list(dict.fromkeys(i for i in ordered if i >= 0))[:8]
    excerpt = []
    for i in sorted(selected):
        line = lines[i]
        entry = {"line":i+1, "text":line[:240]}
        if len(line) > 240:
            entry["omitted_chars"] = len(line)-240
        excerpt.append(entry)
    return {"lines":excerpt, "omitted_lines":len(lines)-len(excerpt), "source_truncated":body.get("truncated") is True}


def failure_evidence(body):
    detail = {}
    for key in ("code","message","error"):
        value = body.get(key)
        if isinstance(value,str) and value:
            detail[key] = value[:320]
            if len(value)>320:
                detail[key+"_omitted_chars"] = len(value)-320
            elif type(body.get(key+"_omitted_chars")) is int:
                detail[key+"_omitted_chars"] = body[key+"_omitted_chars"]
    if type(body.get("exit_code")) is int:
        detail["exit_code"] = body["exit_code"]
    return detail


@lru_cache(maxsize=1024)
def receipt_header(path, file_stamp):
    # QSaveFile atomically replaces running receipts. Cache only their headers.
    row = state_file(path)
    call_id = row.get("id")
    identity = [row.get(k) for k in ("thread", "turn", "id")]
    if not all(isinstance(x, str) and x for x in identity) or path.stem != digest("\0".join(identity).encode()):
        return {}
    h = {k:row.get(k) for k in ("session", "thread", "turn", "ticketNumber", "ticketRevision", "cwd", "name",
                                "startedMs", "status", "importsVersion", "workspaceId")}
    h["call_id"] = call_id
    h["receipt_path"] = path
    arguments = row.get("args", {})
    h["path"] = arguments.get("path", "")
    if row.get("status") in ("failed","cancelled") and h["name"] in EDIT_TOOLS and isinstance(arguments,dict):
        field = "content" if h["name"] == "ticket_create_file" else "new_text"
        text = arguments.get(field)
        if isinstance(text,str):
            h["draft"] = {"draft_id":path.stem,"path":h["path"],"kind":"file" if field == "content" else "replacement",
                          "characters":len(text)}
            if field == "new_text":
                h["draft"].update({k:arguments[k] for k in ("start_line","end_line","expected_version") if k in arguments})
    h["used_draft"] = arguments.get("draft_id")
    h["operation"] = digest(json.dumps([h["name"], arguments], sort_keys=True).encode())
    output = row.get("output", "")
    if h["name"] == "run_isolated_command" and type(row.get("workspaceChanged")) is bool:
        h["workspace_changed"] = row["workspaceChanged"]
        if not row["workspaceChanged"] and isinstance(output, str):
            h["observation"] = digest(output.encode())
    if isinstance(h["name"], str) and h["name"].startswith("ticket_") and output:
        try:
            payload = json.loads(output)
        except ValueError:
            payload = {}
        if isinstance(payload, dict):
            if h["name"] == "ticket_read_file" and payload.get("ok") is True:
                lines = payload.get("lines", [])
                numbers = [v.get("number") for v in lines if isinstance(v, dict)] if isinstance(lines, list) else []
                if (numbers and len(numbers) == len(lines) and all(type(n) is int for n in numbers)
                        and numbers[0] > 0 and all(b == a + 1 for a,b in zip(numbers, numbers[1:]))):
                    h["read_range"] = [numbers[0], numbers[-1]]
            if h["name"] == "ticket_checkpoint" and payload.get("ok") is True:
                h["decision"] = {k: payload[k] for k in ("next", "reason") if isinstance(payload.get(k), str)}
            h["result"] = {k:payload[k] for k in ("ok", "kind", "error", "code", "status", "version", "exit_code",
                                                   "candidate_version", "system", "cwd", "mode", "artifact_path",
                                                   "reused", "original_call_id") if k in payload}
            if row.get("status") == "failed":
                h["failure"] = failure_evidence(payload)
                if h["name"] == "ticket_build" and payload.get("kind") == "build":
                    h["diagnostics"] = build_diagnostics(payload)
            if h["name"] in DISCOVERY_TOOLS:
                h["observation"] = payload.get("version") or digest(output.encode())
            if h["name"] in ("ticket_search_text","ticket_find_files","ticket_list_directory") and payload.get("ok"):
                matches = payload.get("matches", payload.get("entries"))
                if isinstance(matches,list):
                    sample = []
                    for item in matches[:3]:
                        match = {"path":item} if isinstance(item,str) else item
                        if isinstance(match,dict) and isinstance(match.get("path"),str) and len(match["path"]) <= 240:
                            sample.append({k:match[k] for k in ("path","line","type") if k in match})
                    h["lookup"] = {"records_on_page":len(matches),"sample":sample,
                                   **{k:arguments[k] for k in ("query","pattern","offset") if k in arguments},
                                   **{k:payload[k] for k in ("truncated","next_offset","skipped") if k in payload}}
    return h


def merge_ranges(ranges):
    merged = []
    for start, end in sorted(ranges):
        if merged and start <= merged[-1][1] + 1:
            merged[-1][1] = max(merged[-1][1], end)
        else:
            merged.append([start, end])
    return merged


def current_file_version(workspace, relative):
    # Only confirm the hash. All forwarded text comes from an actual completed tool read.
    parts = relative.split("/")
    if any(p in ("", ".", "..") or ":" in p or "\\" in p for p in parts):
        return None
    path = workspace
    try:
        for part in parts:
            path = path / part
            info = path.lstat()
            if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & 0x400:
                return None
        if not stat.S_ISREG(info.st_mode) or info.st_size > 8 * 1024 * 1024:
            return None
        with path.open("rb") as stream:
            data = stream.read(8 * 1024 * 1024 + 1)
        return digest(data) if len(data) <= 8 * 1024 * 1024 else None
    except OSError:
        return None


def retained_source(pages, char_budget, locations=()):
    # A later page must not evict all source from an earlier patch site.
    candidates = []
    for row in list(pages.values())[-4:][::-1]:
        recorded = state_file(row["receipt_path"])
        if recorded.get("id") != row["call_id"] or recorded.get("status") != "completed":
            continue
        try:
            body = json.loads(recorded["output"])
        except (KeyError, TypeError, ValueError):
            continue
        if not isinstance(body,dict) or body.get("version") != row["result"]["version"] or body.get("path") != row["path"]:
            continue
        lines = [(line["number"],line["text"]) for line in body.get("lines", []) if isinstance(line,dict) and
                 line.get("truncated") is False and type(line.get("number")) is int and isinstance(line.get("text"),str)]
        if lines:
            # Center the beginning of the excerpt just before the latest matching
            # search hit. Text always comes from the verified numbered read itself.
            index = {n:i for i,(n,_) in enumerate(lines)}
            start = next((max(0,index[n]-2) for n in locations if n in index), 0)
            candidates.append(lines[start:] + lines[:start])
    selected = {}
    def take(page, available_chars, available_lines):
        used = 0
        for n, text in page:
            if n in selected:
                continue
            cost = len(text) + 1
            if cost > available_chars - used or not available_lines:
                break
            selected[n] = text
            available_lines -= 1
            used += cost
        return used
    # First share the allowance across pages, then use any unspent part on
    # the most recent evidence. Overlapping lines are charged only once.
    for i, page in enumerate(candidates):
        left = len(candidates) - i
        char_budget -= take(page, char_budget // left, (48-len(selected)) // left)
    for page in candidates:
        char_budget -= take(page, char_budget, 48-len(selected))
    blocks = []
    for start, end in merge_ranges((n, n) for n in selected):
        blocks.append({"start_line":start, "end_line":end, "text":"\n".join(selected[i] for i in range(start,end+1))})
    return blocks


def lookup_control(rows):
    """Bind the next tool menu to durable evidence from this ticket revision."""
    coverage, observed = {}, set()
    recent = deque(maxlen=6)
    decision, attempted = None, False
    prepared, replans = False, 0
    empty_inspections = 0
    observations = 0
    inspect_novel = False
    for row in rows:
        name = row["name"]
        if row["status"] in ("running", "cancelled"):
            continue
        body = row.get("result", {})
        if name == "ticket_checkpoint":
            if row.get("decision", {}).get("next"):
                if decision and decision["next"] == "inspect" and attempted:
                    empty_inspections = 0 if inspect_novel else empty_inspections + 1
                replans = replans + 1 if decision and not attempted else 0
                decision = {**row["decision"], "call_id": row["call_id"]}
                recent.clear()
                observations = 0
                attempted, inspect_novel, prepared = False, False, False
            continue
        if (decision and not attempted and not prepared and decision["next"] in ("change","verify")
                and name == "ticket_read_file"):
            prepared = True
        else:
            attempted = True
        observed_command = name == "run_isolated_command" and row.get("workspace_changed") is False
        if name in EDIT_TOOLS or name == "ticket_build" or name == "run_isolated_command" and not observed_command:
            # Even a failed build/patch returns new diagnostics. A shell may change any file.
            recent.clear()
            observations = 0
            decision, empty_inspections = None, 0
            if name == "run_isolated_command":
                coverage.clear()
                observed.clear()
            elif name in EDIT_TOOLS and body.get("status") in ("added", "modified"):
                observed.clear()
                coverage.pop(row["path"], None)
            continue
        if (name not in DISCOVERY_TOOLS and not observed_command
                or row["status"] != "completed" or body.get("ok") is False):
            continue
        fingerprint = row["operation"], row.get("observation")
        redundant = bool(fingerprint[1]) and fingerprint in observed
        observed.add(fingerprint)
        if row.get("read_range") and body.get("version"):
            lo, hi = row["read_range"]
            version, spans = coverage.get(row["path"], (None, []))
            if version != body["version"]:
                spans = []
            redundant = any(a <= lo and hi <= b for a,b in spans)
            others = []
            for a,b in spans:
                if a <= hi + 1 and lo <= b + 1:
                    lo, hi = min(lo,a), max(hi,b)
                else:
                    others.append((a,b))
            coverage[row["path"]] = body["version"], [*others, (lo,hi)]
        if not redundant:
            inspect_novel = True
            empty_inspections = 0
        observations += 1
        recent.append(redundant)
    if decision and not attempted:
        return {"stage":"act", "decision":decision,
                "preparatory_read":decision["next"] in ("change","verify") and not prepared,
                "allow_replan":replans < 2, "allow_inspection":empty_inspections < 2}
    # Inspectors keep paging through new evidence. Repeatedly selecting inspection must
    # yield new evidence, otherwise the host offers verification, changes or a report.
    stalled_inspection = decision and decision["next"] == "inspect" and recent and not inspect_novel
    if recent and recent[-1] and (stalled_inspection or len(recent) == recent.maxlen and sum(recent) >= 3):
        exhausted = bool(stalled_inspection and empty_inspections >= 1)
        return {"stage":"checkpoint", "recent":len(recent), "covered":sum(recent),
                "allow_inspection":not exhausted}
    if observations >= 16:
        # Novel queries and different shell pipelines may still occupy an entire work order.
        # Review the purpose of the next step without treating new evidence as a duplicate.
        return {"stage":"checkpoint","trigger":"evidence_review", "observations":observations,
                "recent":len(recent),"covered":sum(recent),"allow_inspection":True}
    return None


def lookup_progress(rows, assigned, siblings):
    """Summarize actual calls. Directory ownership never restricts read access."""
    queries = [r for r in rows if r["name"] in DISCOVERY_TOOLS and r["status"] == "completed"]
    recent = queries[-16:]
    scopes = {"assigned": assigned, "sibling": [d for other in siblings for d in other["directories"]]}
    counts = dict(assigned=0, sibling=0, other=0)
    repeated, seen, paths = 0, set(), {}
    for row in recent:
        path = row["path"] or "."
        location = next((k for k, dirs in scopes.items()
                         if any(d == "." or path == d or path.startswith(d + "/") for d in dirs)), "other")
        counts[location] += 1
        paths.pop(path,None)
        paths[path] = None
        fingerprint = row["operation"], row.get("observation")
        if fingerprint[1]:
            repeated += fingerprint in seen
            seen.add(fingerprint)
    control = lookup_control(rows)
    return {**({"lookup_control":control} if control else {}), "completed_lookups":len(queries),
            "completed_edits":sum(r["name"] in EDIT_TOOLS and r["status"] == "completed"
                                  and r.get("result",{}).get("status") in ("added","modified") for r in rows),
            "recent_lookups":len(recent), "scope_counts":counts, "recent_paths":list(paths)[-4:],
            "same_query_and_result_repeats":repeated}


def tool_progress(profile, project, actor, thread, number, revision, assigned, siblings):
    ticket_dir = profile / "workspaces" / digest(project.encode()) / "tickets" / str(number)
    identity = state_file(ticket_dir / "identity.json")
    workspace = io_path(identity["projectRoot"]) if identity.get("projectRoot") else ticket_dir / "workspace"
    result = {"edits": [], "reads": [], "last_build": None, "pending": [], "last_failure": None}
    if (not identity.get("workspaceId")
            or (identity.get("actorId"), identity.get("projectId"), identity.get("number")) != (actor, project, number)):
        return result, {}
    rows = []
    for path in (profile / "project-tool-runs" / digest(actor.encode())).glob("*.json"):
        stat = path.stat()
        row = receipt_header(path, (stat.st_ino, stat.st_mtime_ns, stat.st_size))
        if ((row.get("session"), row.get("thread"), row.get("ticketNumber"), row.get("ticketRevision"), row.get("workspaceId")) ==
                (actor, thread, number, revision, identity["workspaceId"])
                and Path(row["cwd"]).is_absolute() and io_path(row["cwd"]) == workspace):
            rows.append(row)
    rows.sort(key=lambda r:(r["startedMs"], r["call_id"]))
    edits, reads, recent_reads, folded, pending = {}, {}, {}, {}, {}
    repeated_queries = {}
    lookups = {}
    imports = ticket_dir / "imports.json"
    imports_raw = imports.read_bytes() if imports.exists() else b""
    imports_version = digest(imports_raw)
    import_time_ms = imports.stat().st_mtime_ns // 1_000_000 if imports_raw else None
    imported = json.loads(imports_raw) if imports_raw else {}
    if imported.get("files") or imported.get("pending"):
        paths = sorted(imported.get("files", {}))
        result["imported_files"] = {"count":len(paths), "paths":paths[:16], "version":imports_version,
                                    "pending":(imported.get("pending") or {}).get("path")}
    drafts = {}
    for row in rows:
        key, name, status, path = (row[k] for k in ("call_id","name","status","path"))
        if row.get("draft"):
            drafts[path] = row["draft"]
        entry = {"call_id":key, "tool":name, "status":status}
        if path:
            entry["path"] = path
        body = row.get("result", {})
        # Older Qt hosts only stamped build receipts. In workspaces with imports,
        # accept unstamped observations strictly after the latest import ledger write.
        # Source excerpts additionally require an exact current SHA below.
        stamp = row["importsVersion"]
        current_generation = not imported.get("pending") and (
            stamp == imports_version or stamp is None and (
                import_time_ms is None or type(row["startedMs"]) is int and row["startedMs"] > import_time_ms))
        shell_may_change = name == "run_isolated_command" and row.get("workspace_changed") is not False
        mutation = shell_may_change or name in EDIT_TOOLS and (
            status != "failed" and body.get("status") != "unchanged")
        if result["last_build"] and (mutation or name == "run_isolated_command"):
            result["last_build"]["current"] = False
        if shell_may_change:
            for file, keys in reads.items():
                for old in keys:
                    folded[old] = f"Historical read of {file}. Command {key} may have changed the workspace."
            reads.clear()
            recent_reads.clear()
            for edit in edits.values():
                edit["current"] = False
        if mutation:
            repeated_queries.clear()
            lookups.clear()
        if status in ("running", "cancelled"):
            # A supervisor crash may leave private files even when the command's final exit is unknown.
            pending[row["operation"]] = {**entry,"outcome":"confirm_before_retry"}
            continue
        if status == "completed":
            pending.pop(row["operation"], None)
        if status == "failed":
            result["last_failure"] = {**entry, **(row.get("failure") or {"code":"tool_failed"})}
        elif status == "completed" and result["last_failure"]:
            failed = result["last_failure"]
            if (name,path) == (failed["tool"],failed.get("path","")):
                result["last_failure"] = None
        if name in EDIT_TOOLS and status == "completed" and body.get("ok") is True and path:
            if row.get("used_draft") and row["used_draft"] == drafts.get(path,{}).get("draft_id"):
                if result["last_failure"] and result["last_failure"].get("path")==path:
                    result["last_failure"] = None
                drafts.pop(path,None)
            if body.get("status") != "unchanged":
                edits.pop(path,None)
                edits[path] = {**entry,"version":body.get("version"),"change":body.get("status"),"current":True}
                recent_reads.pop(path,None)
                for old in reads.pop(path,[]):
                    folded[old] = f"Earlier file contents superseded by edit {key}. Read {path} for current contents."
        elif name == "ticket_read_file" and status == "completed" and path and body.get("ok") is True:
            # Numbered source reads can survive an unrelated, completed import:
            # their original bytes are independently provable by file hash.
            verify_source = not imported.get("pending") and bool(row.get("read_range"))
            if not current_generation and not verify_source:
                folded[key] = f"Historical read of {path} before an import. Revalidate its version before editing."
                continue
            previous = recent_reads.pop(path,None) or {}
            pages = previous.get("pages", {})
            if previous.get("version") != body.get("version"):
                for old in reads.pop(path,[]):
                    folded[old] = f"Earlier file version superseded by read {key}."
                pages = {}
            if row.get("read_range"):
                interval = tuple(row["read_range"])
                pages.pop(interval,None)
                pages[interval] = row
            reads.setdefault(path,[]).append(key)
            recent_reads[path] = {**entry, "version":body.get("version"), "pages":pages}
            if path in edits:
                edits[path]["current"] = edits[path]["version"] == body.get("version")
        elif name == "ticket_build" and body.get("kind") == "build" and type(body.get("exit_code")) is int:
            result["last_build"] = {**entry,"exit_code":body["exit_code"], "candidate_version":body.get("candidate_version"),
                                    "current": not identity.get("projectRoot") and bool(body.get("candidate_version")) and row["importsVersion"] == imports_version}
            # Receipts predating build modes can only be evidence for an ordinary build.
            result["last_build"]["mode"] = body.get("mode", "default")
            if row.get("diagnostics"):
                result["last_build"]["diagnostics"] = row["diagnostics"]
            for k in ("system","cwd","artifact_path","reused","original_call_id"):
                if k in body:
                    result["last_build"][k] = body[k]
        if name in DISCOVERY_TOOLS and status == "completed" and body.get("ok") and row.get("observation"):
            fingerprint = (row["importsVersion"], row["operation"], row["observation"])
            repeated_queries.setdefault(fingerprint, []).append(key)
            if row.get("lookup") and current_generation:
                lookups.pop(row["operation"],None)
                lookups[row["operation"]] = {**entry, **row["lookup"]}

    for calls in repeated_queries.values():
        if len(calls) > 1:
            receipt = json.dumps({"same_result_as":calls[-1]}, separators=(",",":"))
            for old in calls[:-1]:
                folded.setdefault(old, receipt)
    kept = []
    for source in list(recent_reads.values())[-8:]:
        pages = source.pop("pages")
        if not pages:
            continue
        if current_file_version(workspace, source["path"]) != source["version"]:
            for old in reads[source["path"]]:
                folded[old] = f"Historical read of {source['path']}. Its version is no longer current."
            continue
        ranges = merge_ranges(pages)
        source["observed_ranges"] = ranges[-8:]
        if len(ranges) > 8:
            source["omitted_range_count"] = len(ranges) - 8
        kept.append((source, pages))
    # Retain code even after native compaction/recovery erased the preceding tool pairs.
    # Give owned files first claim on four excerpt slots, then most recently read dependencies.
    def priority(pair):
        path = pair[0]["path"]
        return any(d == "." or path == d or path.startswith(d + "/") for d in assigned)
    locations = {}
    for lookup in reversed(list(lookups.values())[-8:]):
        for hit in lookup["sample"]:
            if type(hit.get("line")) is int:
                locations.setdefault(hit["path"],[]).append(hit["line"])
    for source, pages in sorted(reversed(kept), key=priority, reverse=True)[:4]:
        source["exact_excerpts"] = retained_source(pages, 960, locations.get(source["path"], ()))
    result.update(saved_drafts=list(drafts.values())[-16:], workspace_id=identity["workspaceId"], edits=list(edits.values())[-16:],
                  reads=[source for source, _ in kept], edited_path_count=len(edits),
                  pending=list(pending.values())[-12:], pending_count=len(pending))
    if lookups:
        result["recent_discovery_pages"] = list(lookups.values())[-3:]
    result["activity"] = lookup_progress(rows, assigned, siblings)
    build = result.get("last_build")
    waiting = [s["number"] for s in siblings if s.get("status") == "accepted"
               and s.get("phase") in ("queued","waiting","starting")]
    if (waiting and edits and rows and build and build["current"] and build["exit_code"] == 0
            and not build.get("reused") and rows[-1]["call_id"] == build["call_id"]):
        # One green build may be an intermediate step. Distinct green candidates for
        # the same target while another owner waits warrant an explicit handoff decision.
        target = tuple(build.get(k) for k in ("system","cwd","mode"))
        versions = {b["candidate_version"] for row in rows if row["name"] == "ticket_build"
                    and row["status"] == "completed" and (b := row.get("result", {})).get("candidate_version")
                    and b.get("exit_code") == 0 and not b.get("reused")
                    and (b.get("system"),b.get("cwd"),b.get("mode","default")) == target}
        if len(versions) > 1:
            result["activity"]["lookup_control"] = {"stage":"checkpoint", "trigger":"handoff",
                "build_call_id":build["call_id"], "waiting_for_slot":waiting[:16], "allow_inspection":True}
    return result, folded


def sibling_assignments(profile, ticket, context, jobs):
    origin = ticket.get("origin", {})
    if not origin.get("thread") or not origin.get("turn") or ticket.get("parentNumber"):
        return []
    sessions = {member["id"]:member for member in context.get("callable_sessions", [])}
    latest = {job["number"]:job for job in jobs}
    status = {"create":"open","accept":"accepted","deliver":"delivered","sign":"signed","return":"returned","reopen":"returned","withdraw":"withdrawn"}
    siblings = []
    for path in (profile / "collaborations").glob("*.json"):
        if path.stem == str(ticket["number"]):
            continue
        other = state_file(path)
        member = sessions.get(other.get("responder"))
        if (not member or not other.get("events") or other.get("parentNumber") or other.get("origin") != origin
                or other.get("project") != ticket["project"] or other.get("requester") != ticket["requester"]):
            continue
        entry = {"number":other["number"], "title":other["title"], "owner":member["id"], "owner_name":member["name"],
                 "directories":member.get("relative_directories",[]), "status":status[other["events"][-1]["action"]]}
        scheduled = latest.get(other["number"],{})
        if scheduled.get("revision") == len(other["events"]):
            entry["phase"] = scheduled.get("phase")
        siblings.append(entry)
    return sorted(siblings,key=lambda item:item["number"])


def terminal_receipt(index, profile, actor, project, thread, turn, boundary, items):
    # A deliver/sign/return changes the scheduler job before Codex consumes its reply.
    # Authenticate the retired turn and the exact call against the immutable collaboration event.
    # Pair only a completed native tool response in this turn. A provisional
    # call, an error message or a request to change state is not a receipt.
    returned = {item["call_id"]:(i,item) for i,item in enumerate(items) if item.get("type")=="function_call_output"
                and isinstance(item.get("call_id"),str) and item.get("status","completed")=="completed"}
    if not returned or not turn:
        return None
    for previous in index.get("turns", []):
        kind, number, revision = (previous.get(k) for k in ("kind","number","revision"))
        prior_turn = previous.get("turn")
        if (previous.get("owner") != actor or prior_turn != turn
                or kind not in ("execute","review") or not isinstance(number,int) or not isinstance(revision,int)
                or number < 1 or revision < 1):
            continue
        if boundary and previous.get("eventId") and boundary.get("event_id") != previous["eventId"]:
            continue
        if boundary and (boundary.get("project"),boundary.get("kind"),boundary.get("number"),boundary.get("revision")) != (
                project,kind,number,revision):
            continue
        ticket = state_file(profile / "collaborations" / f"{number}.json")
        if ((ticket.get("project"),ticket.get("number"),ticket.get("responder" if kind=="execute" else "requester"))
                != (project,number,actor) or len(ticket.get("events", [])) <= revision):
            continue
        if boundary and any(boundary.get(k) != ticket.get(k) for k in ("requester","responder")):
            continue
        event = ticket["events"][revision]
        action = event.get("action")
        if event.get("actor") != actor or action not in (("deliver",) if kind == "execute" else ("sign","return")):
            continue
        version = sum(e["action"] == "deliver" for e in ticket["events"][:revision+1])
        expected = {"number":number,"revision":revision+1,"delivery_version":version,"requester":ticket["requester"],
                    "responder":ticket["responder"],"status":{"deliver":"delivered","return":"returned","sign":"signed"}[action]}
        for i in range(len(items)-1,-1,-1):
            call = items[i]
            key = call.get("call_id")
            if (not isinstance(key,str) or not key or key not in returned or returned[key][0]<=i or call.get("type")!="function_call"
                    or call.get("status","completed")!="completed" or call.get("namespace") not in (None,"","functions","mcp__gamesprout_project")
                    or call.get("name","").removeprefix("mcp__gamesprout_project__") != "collaboration_request"):
                continue
            op = json.dumps([actor,thread,prior_turn,key], ensure_ascii=False, separators=(",",":")).encode()
            if event.get("operation") != "mcp:" + digest(op):
                continue
            output = returned[key][1].get("output")
            # Codex may wrap the JSON result with a leading elapsed-time text part.
            if isinstance(output,list) and output and isinstance(output[-1],dict):
                output = output[-1].get("text") if output[-1].get("type") in ("input_text","text","output_text") else None
            try:
                receipt, args = json.loads(output), json.loads(call["arguments"])
            except (KeyError, TypeError, ValueError):
                continue
            if (not isinstance(args,dict) or args.get("action")!=action or args.get("number",number)!=number
                    or args.get("revision",revision)!=revision or not isinstance(receipt,dict)
                    or any(receipt.get(k)!=v or type(receipt.get(k)) is not type(v) for k,v in expected.items())):
                continue
            return {"ticket":{"number":number,"revision":revision,"kind":kind,"phase":"completed"},
                    "terminal_receipt":{"action":action,"call_id":key,"recorded_revision":revision+1,"delivery_version":version}}
    return None


def work_context(profile, context, thread, turn, boundary, items=()):
    profile = io_path(profile)
    actor, project = context["agent_id"], context["project_id"]
    if actor != context["session_id"] or not context.get("isolated_work_order"):
        return None, {}
    index = state_file(profile / "collaboration-dispatch.json")
    acknowledgement = terminal_receipt(index,profile,actor,project,thread,turn,boundary,items)
    if acknowledgement:
        return acknowledgement, {}
    jobs = index.get("jobs", [])
    for job in jobs:
        if job.get("owner") != actor or not job.get("hostEvent"):
            continue
        number, rev, kind = job["number"], job["revision"], job["kind"]
        if type(number) is not int or number <= 0 or type(rev) is not int or rev <= 0 or kind not in ("execute","review"):
            continue
        if boundary:
            if (boundary.get("event_id"),boundary.get("project"),boundary.get("number"),boundary.get("revision"),
                boundary.get("kind"), boundary.get("responder" if kind == "execute" else "requester")) != (
                    job["eventId"],project,number,rev,kind,actor):
                continue
            if turn and job.get("turn") and job["turn"] != turn:
                continue
        elif not turn or job.get("turn") != turn:
            continue
        ticket = state_file(profile / "collaborations" / f"{number}.json")
        if (ticket.get("project"),ticket.get("number"),ticket.get("responder" if kind=="execute" else "requester")) != (project,number,actor):
            continue
        events = ticket["events"]
        if len(events) < rev:
            return None, {}
        exact = events[:rev]
        assignment = {"number":number, "revision":rev, "kind":kind, "phase":job["phase"], "title":ticket["title"],
                      "acceptance":ticket["acceptance"], "requester":ticket["requester"], "responder":ticket["responder"],
                      "latest_revision":len(events)}
        if ticket.get("parentNumber"):
            assignment["parent"] = {"number":ticket["parentNumber"], "revision":ticket["parentRevision"]}
        state = {"ticket":assignment}
        if ticket.get("origin",{}).get("userRequest"):
            state["background"] = {"original_user_request":ticket["origin"]["userRequest"]}
        if len(events) > rev:
            state["superseded"] = True
        if exact[-1]["action"] in ("return", "reopen"):
            state["return_reason"] = exact[-1].get("note")
        if job["phase"] == "blocked":
            state["blocked_reason"] = job.get("detail")
        if job.get("resumedFrom"):
            state["resumed_from"] = job["resumedFrom"]
        delivery = next((e for e in reversed(exact) if e["action"] == "deliver"), None)
        if delivery:
            state["delivery"] = {"snapshot":delivery.get("snapshot"), "files":delivery.get("paths",[]),
                                 "submitted_by":delivery.get("actor"), "note":delivery.get("note"),
                                 "version":sum(e["action"]=="deliver" for e in exact)}
        if kind == "execute" and len(events) == rev:
            siblings = sibling_assignments(profile,ticket,context,jobs)
            if siblings:
                state["sibling_assignments"] = siblings[:16]
                state["sibling_count"] = len(siblings)
            progress, folded = tool_progress(profile,project,actor,thread,number,rev,context.get("relative_directories",[]),siblings)
            state.update(progress)
            return state, folded
        return state, {}
    return None, {}
