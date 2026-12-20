"""Project the host's durable work order and tool receipts into one agent's next inference."""
from collections import OrderedDict, deque
import hashlib
import json
import ntpath
import os
from pathlib import Path
import re
import stat
import threading


def declaration_lines(name):
    path = Path(__file__).with_name(name)
    if not path.is_file() and path.parent.name == "ContextBudgetModule":
        path = path.parent.parent / "Shared" / path.name
    return path.read_text(encoding="ascii").splitlines()


def load_ticket_tools():
    tools = {}
    for line in declaration_lines("TicketTools.def"):
        entry = re.fullmatch(r"TICKET_TOOL\(([a-z][a-z0-9_]*), *(File|Inspect|Edit|Process|Stage|Build), *(Query|Serial|Single|Exclusive)\)",line)
        if (not entry or entry[1] in tools or entry[3] == "Query" and entry[2] not in ("File","Inspect")
                or entry[3] == "Serial" and entry[2] == "Stage"):
            raise ValueError("工单工具定义无效")
        tools[entry[1]] = entry[2],entry[3].lower()
    if not tools:
        raise ValueError("缺少工单工具定义")
    return tools


def load_view_inputs():
    """Exceptions to the host's one-path, no-method contract. Never grants a view."""
    inputs = {}
    for line in declaration_lines("ReaViewInputs.def"):
        entry = re.fullmatch(r"REA_VIEW_INPUT\(([a-z][a-z0-9_]*), *([012]), *(true|false)\)",line)
        if not entry or entry[1] in inputs:
            raise ValueError("静态查阅输入定义无效")
        inputs[entry[1]] = int(entry[2]), entry[3] == "true"
    if not inputs:
        raise ValueError("缺少静态查阅输入定义")
    return inputs


TICKET_TOOLS = load_ticket_tools()
FILE_QUERIES = frozenset(k for k,v in TICKET_TOOLS.items() if v == ("File","query"))
INSPECT_TOOLS = frozenset(k for k,(handler,_) in TICKET_TOOLS.items() if handler == "Inspect")
DISCOVERY_TOOLS = FILE_QUERIES | INSPECT_TOOLS
EDIT_TOOLS = frozenset(k for k,(handler,_) in TICKET_TOOLS.items() if handler == "Edit")
CHANGE_TOOLS = frozenset(k for k,(handler,_) in TICKET_TOOLS.items() if handler in ("Edit","Stage"))
COMMAND_TOOLS = frozenset(k for k,(handler,_) in TICKET_TOOLS.items() if handler == "Process")
BUILD_TOOLS = frozenset(k for k,(handler,_) in TICKET_TOOLS.items() if handler == "Build")
PROCESS_TOOLS = COMMAND_TOOLS | BUILD_TOOLS
REVIEW_INTERVAL = 16


def verification_only(*states):
    flags = [state["verificationOnly"] for state in states if isinstance(state,dict) and "verificationOnly" in state]
    if any(type(flag) is not bool for flag in flags):
        raise ValueError("宿主验证权限标记无效，已停止本轮。")
    return any(flags)


def effective_read_page(args):
    """Match the host's page size without crediting any lines until a receipt arrives."""
    start, count = args.get("start_line", 1), args.get("line_count", 80)
    for value in (start, count):
        if type(value) is not int and not (type(value) is float and value.is_integer()):
            return None
    if not 1 <= start <= 8 * 1024 * 1024 or count < 1:
        return None
    return int(start), int(min(count, 200))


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


def process_key(name, arguments):
    """Compare the same operation in a native call and in a host receipt, without retaining the command."""
    values = dict(arguments)
    values.pop("public_note",None)
    cwd = values.pop("cwd",None)
    if isinstance(values.get("command"),str):
        values["command"] = values["command"].strip()
    fresh = False
    if name in BUILD_TOOLS:
        values.setdefault("mode","default")
        fresh = values.pop("fresh",False) is True or values["mode"] == "test"
    return name,cwd,digest(json.dumps(values,sort_keys=True,allow_nan=False).encode()),fresh


def process_target(key, roots):
    name,cwd,parameters,_ = key
    return name,(roots[0] if roots else ".") if cwd is None else cwd,parameters


if os.name == "nt":
    import _winapi
    import msvcrt

    def _open_state(path, flags):
        # A QSaveFile commit can hold DELETE access to the destination.
        # Share the rename while reading one generation via a single handle.
        share_read, share_write, share_delete = 1, 2, 4
        try:
            handle = _winapi.CreateFile(path, _winapi.GENERIC_READ, share_read | share_write | share_delete,
                                        0, _winapi.OPEN_EXISTING, 0, 0)
        except OSError as error:
            error.filename = path
            raise
        try:
            return msvcrt.open_osfhandle(handle, flags)
        except BaseException:
            _winapi.CloseHandle(handle)
            raise


def read_state_bytes(path):
    if os.name != "nt":
        return path.read_bytes()
    with open(path, "rb", buffering=0, opener=_open_state) as source:
        return source.read()


def state_file(path):
    try:
        return json.loads(read_state_bytes(path))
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


class HeaderIndex:
    """Keep compact projections across requests, never raw output or file text."""
    def __init__(self, limit):
        self.entries = OrderedDict()
        self.limit = limit
        self.lock = threading.Lock()

    @staticmethod
    def stamp(path):
        try:
            info = path.lstat()
        except OSError:
            return None
        if not stat.S_ISREG(info.st_mode) or getattr(info, "st_file_attributes", 0) & 0x400:
            return None
        return info.st_dev, info.st_ino, info.st_ctime_ns, info.st_mtime_ns, info.st_size

    def select(self, directory, refs, load):
        """Only follow the host manifest. A missing receipt invalidates this evidence set."""
        rows, missing = [], []
        for stem, expected in refs.items():
            path = directory / (stem + ".json")
            stamp = self.stamp(path)
            if stamp is None:
                if expected:
                    return None
                continue
            with self.lock:
                entry = self.entries.get(path)
                if entry and entry[:2] == (stamp,expected):
                    self.entries.move_to_end(path)
                else:
                    missing.append((path,stamp,expected))
                    continue
            if entry[2]:
                rows.append(entry[2])
        # Keep at least one active revision warm, including unusually long tasks.
        limit = max(self.limit,len(refs))
        for path,stamp,expected in missing:
            row = load(path,stamp,expected)
            if self.stamp(path) != stamp or row is None:
                if expected:
                    return None
                continue
            with self.lock:
                self.entries[path] = stamp,expected,row
                self.entries.move_to_end(path)
                while len(self.entries) > limit:
                    self.entries.popitem(last=False)
            if row:
                rows.append(row)
        return rows


_receipts = HeaderIndex(16384)
_siblings = HeaderIndex(4096)


def unique_fields(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("Ambiguous manifest")
    return obj


def manifest(path, identity, field, expected=None):
    stamp = HeaderIndex.stamp(path)
    if stamp is None or expected is not None and stamp[-1] > 1024*1024:
        return None, None
    try:
        raw = read_state_bytes(path)
        if expected is not None and digest(raw) != expected:
            return None, None
        data = json.loads(raw, object_pairs_hook=unique_fields)
    except (OSError,ValueError,RecursionError):
        return None, None
    if (not isinstance(data,dict) or type(data.get("version")) is not int or data["version"] != 1
            or not isinstance(data.get(field),list)
            or any(type(data.get(k)) is not type(v) or data[k] != v for k,v in identity.items())):
        return None, None
    return data, stamp


def receipt_rows(profile, directory, identity):
    path = directory / f'receipts-{identity["revision"]}.json'
    page, stamp = manifest(path,identity,"items")
    refs = {}
    pages = {}
    head = set()
    while page is not None:
        for item in page["items"]:
            if (not isinstance(item,dict) or any(not isinstance(item.get(k),str)
                    or not re.fullmatch("[0-9a-f]{64}",item[k]) for k in ("id","sha256")) or item["id"] in refs):
                return None
            refs[item["id"]] = item["sha256"]
            if not pages:
                head.add(item["id"])
        if "previous" not in page:
            break
        previous = page["previous"]
        if not isinstance(previous,str) or not re.fullmatch("[0-9a-f]{64}",previous):
            return None
        source = directory / f"{path.stem}-{previous}.json"
        if source in pages:
            return None
        page, pages[source] = manifest(source,identity,"items",previous)
        if page is None or len(page["items"]) != 256:
            return None
    if page is None:
        return None
    run_dir = profile / "project-tool-runs" / digest(identity["session"].encode())
    rows = _receipts.select(run_dir,refs,receipt_header)
    if rows is None or any(HeaderIndex.stamp(source) != saved for source,saved in pages.items()):
        return None
    for row in rows:
        if (row["session"] != identity["session"] or row["workspaceId"] != identity["workspaceId"]
                or row["ticketDirectory"] != directory
                or type(row["ticketNumber"]) is not int or row["ticketNumber"] != identity["number"]
                or type(row["ticketRevision"]) is not int or row["ticketRevision"] != identity["revision"]
                or row["status"] not in ("completed","failed","cancelled","unknown","running")
                or row["status"] == "running" and row["receipt_path"].stem not in head):
            return None
    return rows if HeaderIndex.stamp(path) == stamp else None


def reserved_output(path):
    """Recognize aliases for denial only. Never normalize them into a grant."""
    if not isinstance(path,str):
        return False
    return any(value.partition("\\")[0].rstrip(" .").casefold() == "@output"
               for value in (path.replace("/","\\"),ntpath.normpath(path)))


def receipt_header(path, file_stamp, expected=None):
    # QSaveFile atomically replaces running receipts. Cache only their headers.
    try:
        raw = read_state_bytes(path)
        if expected and digest(raw) != expected:
            return None
        row = json.loads(raw,object_pairs_hook=unique_fields)
    except (OSError, ValueError, RecursionError):
        return None
    if (not isinstance(row, dict) or not isinstance(row.get("args", {}), dict)
            or "importsVersion" in row or not isinstance(row.get("ticketDirectory"),str)
            or not os.path.isabs(row["ticketDirectory"])):
        return None
    call_id = row.get("id")
    identity = [row.get(k) for k in ("thread", "turn", "id")]
    if not all(isinstance(x, str) and x for x in identity) or path.stem != digest("\0".join(identity).encode()):
        return None
    h = {k:row.get(k) for k in ("session", "thread", "turn", "ticketNumber", "ticketRevision", "cwd", "name",
                                "startedMs", "status", "workspaceId")}
    h["ticketDirectory"] = io_path(row["ticketDirectory"])
    h["call_id"] = call_id
    if not isinstance(h["name"],str):
        return None
    h["receipt_path"] = path
    arguments = row.get("args", {})
    # An inspection without a file has no project observation. Its native
    # identity still belongs to the turn, even after history compaction.
    if h["name"] in INSPECT_TOOLS and "path" not in arguments:
        return dict(h,identity_only=True)
    h["path"] = arguments.get("path", "")
    if not isinstance(h["path"], str):
        return None
    if reserved_output(h["path"]):
        # This namespace is never a source path, even when the project
        # contains a directory with the same spelling.
        relative = h["path"].removeprefix("@output/")
        if (relative == h["path"] or reserved_output(relative) or "\\" in relative or ":" in relative
                or any(not part or part.endswith(("."," ")) for part in relative.split("/"))
                or "root" in arguments or "cwd" in arguments
                or not (h["name"] == "ticket_create_file" or
                        h["name"] == "ticket_stage_text" and arguments.get("kind") in ("more","file"))
                or not isinstance(row.get("outputDirectory"),str) or not row["outputDirectory"]
                or not isinstance(row.get("outputDriveIdentity"),str)):
            return dict(h,identity_only=True)
        h["output_root"] = row["outputDirectory"]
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
    if h["name"] in PROCESS_TOOLS:
        h["process"] = process_key(h["name"],arguments)
        if (row.get("started") is False and h["status"] in ("failed","cancelled")
                and "processAction" not in row and "processCandidate" not in row):
            h["not_started"] = True
        if "processCandidate" in row:
            version = row["processCandidate"]
            if not isinstance(version,str) or not re.fullmatch("[a-f0-9]{64}",version):
                return None
            h["process_candidate"] = version
    output = row.get("output", "")
    if (h["name"] in COMMAND_TOOLS and h["status"] in ("completed","failed")
            and type(row.get("workspaceChanged")) is bool):
        h["workspace_changed"] = row["workspaceChanged"]
        if not row["workspaceChanged"] and isinstance(output, str):
            h["observation"] = digest(output.encode())
    if h["name"] in TICKET_TOOLS and h["name"] not in COMMAND_TOOLS and output:
        try:
            payload = json.loads(output, object_pairs_hook=unique_fields)
        except (TypeError, ValueError):
            payload = {}
        if isinstance(payload, dict):
            if (h["name"] in EDIT_TOOLS and payload.get("ok") is True and payload.get("path") == h["path"]
                    and payload.get("status") in ("added","modified") and isinstance(payload.get("version"),str)
                    and re.fullmatch("[0-9a-f]{64}",payload["version"]) and payload.get("base_version") != payload["version"]):
                h["committed_edit"] = True
            if "output_root" in h and h["name"] == "ticket_create_file" and h["status"] == "completed":
                if (payload.get("ok") is not True or payload.get("path") != h["path"] or output != row.get("summary")
                        or payload.get("output_path") != h["output_root"] + h["path"][len("@output"):]
                        or not all(isinstance(v,str) and re.fullmatch("[0-9a-f]{64}",v)
                                   for v in (row.get("publicationId"),payload.get("version")))):
                    return dict(h,identity_only=True)
                h["output_path"] = payload["output_path"]
            if h["name"] in INSPECT_TOOLS:
                # Count an inspection as a lookup only. Never promote binary strings
                # into source excerpts, workflow proof or a new instruction.
                h["result"] = {"ok":payload.get("ok") is True}
                if h["result"]["ok"] and h["status"] == "completed":
                    # Whether the same page was served from memory is not new evidence.
                    payload.pop("cache_hit", None)
                    h["observation"] = digest(json.dumps(payload, sort_keys=True).encode())
                elif h["status"] == "failed":
                    h["failure"] = failure_evidence(payload)
                return h
            if (h["name"] == "ticket_stage_text" and h["status"] == "completed" and payload.get("ok") is True
                    and payload.get("draft_id") == path.stem and payload.get("path") == h["path"]
                    and payload.get("kind") in ("more","file","replacement")):
                h["draft"] = {k:payload.get(k) for k in ("draft_id","path","kind","parts","bytes")}
            if h["name"] == "ticket_read_file" and row.get("status") == "completed" and payload.get("ok") is True:
                lines = payload.get("lines")
                numbers = [v.get("number") for v in lines if isinstance(v, dict)] if isinstance(lines, list) else []
                start, count = effective_read_page(arguments) or (0, 0)
                numbered = (start > 0
                            and isinstance(lines,list) and len(numbers) == len(lines) <= count
                            and all(type(n) is int and n == start+i for i,n in enumerate(numbers)))
                next_line = payload.get("next_line")
                if numbered and ("next_line" not in payload or
                                 type(next_line) is int and (next_line == 0 or numbers and next_line == numbers[-1]+1)):
                    if numbers:
                        h["read_range"] = [numbers[0], numbers[-1]]
                    if payload.get("path") == h["path"] and isinstance(payload.get("version"),str):
                        h["read_digest"] = expected or digest(raw)
                        if ("next_line" in payload and all(type(line.get("truncated")) is bool
                                and isinstance(line.get("text"),str) for line in lines)):
                            h["read_start"], h["read_count"], h["read_next"] = start, count, next_line
                            delivered = [(line["number"],line["text"],line["truncated"]) for line in lines]
                            h["page_digest"] = digest(json.dumps([next_line, delivered],separators=(",",":")).encode())
                            h["verified_read_ranges"] = merge_ranges((n,n) for n,line in zip(numbers,lines)
                                                                    if not line["truncated"])
            if h["name"] == "ticket_checkpoint" and payload.get("ok") is True:
                h["decision"] = {k: payload[k] for k in ("next", "reason") if isinstance(payload.get(k), str)}
            h["result"] = {k:payload[k] for k in ("ok", "kind", "status", "version", "exit_code",
                                                   "candidate_version", "system", "cwd", "mode", "artifact_path",
                                                   "reused", "original_call_id", "evidence_kind", "source_read_only") if k in payload}
            if row.get("status") == "failed":
                h["failure"] = failure_evidence(payload)
                if h["name"] in BUILD_TOOLS and payload.get("kind") == "build":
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
                    if h["name"] == "ticket_list_directory" and not arguments.get("offset") and h["path"] in ("","."):
                        entries = [x["path"] for x in matches[:64] if isinstance(x,dict) and
                                   isinstance(x.get("path"),str) and len(x["path"]) <= 240]
                        h["root_inventory"] = {"paths":entries, "complete":payload.get("next_offset")==-1
                                               and not payload.get("truncated") and len(entries)==len(matches)}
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
    if reserved_output(relative):
        return None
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


def retained_source(pages, byte_budget, locations=(), requested=None, max_lines=48):
    # A later page must not evict all source from an earlier patch site.
    candidates = []
    selected = {}
    if requested:
        lo, hi = requested
    recent = set()
    restored_deliveries = set()
    for row in reversed(pages):
        span = tuple(row.get("read_range", ()))
        delivery = row.get("page_digest")
        if not span or delivery in restored_deliveries:
            continue
        targeted = requested and span[0] <= hi and lo <= span[1]
        if targeted and (len(selected) >= max_lines or byte_budget <= 0):
            break
        if targeted and "verified_read_ranges" in row:
            targeted = any(n not in selected for a,b in row["verified_read_ranges"]
                           for n in range(max(lo,a),min(hi,b)+1))
        if not targeted and (span in recent or len(recent) >= 4):
            continue
        try:
            raw = read_state_bytes(row["receipt_path"])
            # This binds the reopened text to every original identity field, arguments and output.
            if digest(raw) != row["read_digest"]:
                continue
            body = json.loads(json.loads(raw)["output"])
        except (OSError, KeyError, TypeError, ValueError):
            continue
        recent.add(span)
        if delivery:
            restored_deliveries.add(delivery)
        lines = []
        for line in body["lines"]:
            if line.get("truncated") is not False or not isinstance(line.get("text"),str):
                continue
            text = line["text"]
            try:
                cost = len(text.encode("utf-8")) + 1  # Include the newline for each retained line.
            except UnicodeEncodeError:
                continue
            lines.append((line["number"],text,cost))
        if lines:
            if targeted:
                for n,text,cost in lines:
                    if lo <= n <= hi and n not in selected and len(selected) < max_lines and cost <= byte_budget:
                        selected[n] = text
                        byte_budget -= cost
            # Center the beginning of the excerpt just before the latest matching
            # search hit. Text always comes from the verified numbered read itself.
            if len(candidates) < 4:
                index = {n:i for i,(n,_,_) in enumerate(lines)}
                start = next((max(0,index[n]-2) for n in locations if n in index), 0)
                candidates.append(lines[start:] + lines[:start])
    def take(page, available_bytes, available_lines):
        used = 0
        for n, text, cost in page:
            if n in selected:
                continue
            if cost > available_bytes - used or not available_lines:
                break
            selected[n] = text
            available_lines -= 1
            used += cost
        return used
    # First share the allowance across pages, then use any unspent part on
    # the most recent evidence. Overlapping lines are charged only once.
    for i, page in enumerate(candidates):
        left = len(candidates) - i
        byte_budget -= take(page, byte_budget // left, (max_lines-len(selected)) // left)
    for page in candidates:
        byte_budget -= take(page, byte_budget, max_lines-len(selected))
    blocks = []
    for start, end in merge_ranges((n, n) for n in selected):
        blocks.append({"start_line":start, "end_line":end, "text":"\n".join(selected[i] for i in range(start,end+1))})
    return blocks


def missing_read_ranges(source, excerpts):
    """Return requested line numbers still missing from the exact text in this request."""
    lo, hi = source["requested_range"]
    hi = min(hi,source.get("eof_line",hi),source.get("empty_from",hi+1)-1)
    gaps = []
    for block in sorted(excerpts, key=lambda entry:entry["start_line"]):
        if block["start_line"] > hi:
            break
        if lo < block["start_line"]:
            gaps.append([lo,block["start_line"]-1])
        lo = max(lo,block["end_line"]+1)
    if lo <= hi:
        gaps.append([lo,hi])
    return gaps


def lookup_control(rows, verified_reads=(), active_turn=None):
    """Bind the next tool menu to durable evidence from this ticket revision."""
    coverage, observed = {}, {}
    recent = deque(maxlen=6)
    # Revision history is evidence, not a failed attempt in a newly resumed turn.
    repeated_queries = shell_observations = 0
    decision, attempted = None, False
    prepared, replans = False, 0
    empty_inspections = 0
    observations = 0
    inspect_novel = False
    inspected_file = False
    repeated_reads = 0
    current = {source["path"]:source for source in verified_reads}
    for row in rows:
        name = row["name"]
        if row["status"] in ("running", "cancelled"):
            continue
        body = row.get("result", {})
        if name == "ticket_checkpoint":
            if row["status"] == "completed" and row.get("decision", {}).get("next"):
                if decision and decision["next"] == "inspect" and attempted:
                    empty_inspections = 0 if inspect_novel or inspected_file else empty_inspections + 1
                replans = replans + 1 if decision and not attempted else 0
                decision = {**row["decision"], "call_id": row["call_id"]}
                recent.clear()
                observations = 0
                repeated_queries = shell_observations = 0
                attempted, inspect_novel, prepared, inspected_file = False, False, False, False
            continue
        if (decision and not attempted and not prepared and decision["next"] in ("change","verify")
                and name == "ticket_read_file"):
            prepared = True
        else:
            attempted = True
        observed_command = name in COMMAND_TOOLS and row.get("workspace_changed") is False
        if name in EDIT_TOOLS or name in PROCESS_TOOLS and not observed_command:
            # Even a failed build/patch returns new diagnostics. A shell may change any file.
            recent.clear()
            observations = 0
            repeated_queries = shell_observations = 0
            repeated_reads = 0
            decision, empty_inspections = None, 0
            if name in COMMAND_TOOLS:
                coverage.clear()
                observed.clear()
            elif name in EDIT_TOOLS and body.get("status") in ("added", "modified"):
                observed.clear()
                coverage.pop(row["path"], None)
            continue
        if name != "ticket_read_file":
            repeated_reads = 0
        if (name not in DISCOVERY_TOOLS and not observed_command
                or row["status"] != "completed" or body.get("ok") is False):
            continue
        fingerprint = row["operation"], row.get("page_digest", row.get("observation"))
        redundant = bool(fingerprint[1]) and fingerprint in observed
        # A restored worker may recheck its inventory. Only a query already answered
        # in this turn counts towards a lookup loop. File coverage remains revision-wide.
        in_turn = not active_turn or row.get("turn") == active_turn
        if in_turn and name != "ticket_read_file" and redundant and observed[fingerprint] == row.get("turn"):
            repeated_queries += 1
        else:
            repeated_queries = 0
        observed[fingerprint] = row.get("turn")
        shell_observations += int(in_turn and observed_command)
        if name == "ticket_read_file":
            inspected_file = True
            source = current.get(row["path"])
            if not source or source["version"] != body.get("version") or "verified_read_ranges" not in row:
                repeated_reads = 0
                recent.clear()
                observations += int(not redundant)
                continue
            spans = coverage.setdefault(row["path"], [])
            interval = row.get("read_range")
            request = [row["read_start"],row["read_start"] + row["read_count"] - 1]
            repeated_page = redundant and request in source.get("replayed_pages", ())
            if interval:
                lo, hi = interval
                redundant = repeated_page or (any(a <= lo and hi <= b for a,b in spans)
                                               and any(a <= lo and hi <= b for a,b in source.get("replayed_ranges", ())))
                coverage[row["path"]] = merge_ranges([*spans, *row["verified_read_ranges"]])
            else:
                redundant = repeated_page or redundant and request[0] >= source.get("empty_from", float("inf"))
            repeated_reads = repeated_reads + 1 if redundant else 0
        if not redundant:
            inspect_novel = True
            empty_inspections = 0
        observations += int(name != "ticket_read_file" or not redundant)
        recent.append(redundant)
    if decision and not attempted:
        return {"stage":"act", "decision":decision,
                "preparatory_read":decision["next"] in ("change","verify") and not prepared,
                "allow_replan":replans < 2, "allow_inspection":empty_inspections < 2}
    if repeated_reads >= 2 or repeated_reads and decision and decision["next"] == "inspect":
        return {"stage":"read_stall", "consecutive_repeats":repeated_reads}
    # Inspectors keep paging through new evidence. Repeatedly selecting inspection must
    # yield new evidence, otherwise the host offers verification, changes or a report.
    stalled_inspection = decision and decision["next"] == "inspect" and recent and not inspect_novel
    if not repeated_reads and recent and recent[-1] and (stalled_inspection or repeated_queries >= 3):
        exhausted = bool(stalled_inspection and empty_inspections >= 1)
        return {"stage":"checkpoint", "recent":len(recent), "covered":sum(recent),
                "allow_inspection":empty_inspections < 2 and not exhausted}
    if observations >= REVIEW_INTERVAL:
        # The periodic review is advisory for structured queries, including negative
        # search results. Opaque shell output has no verifiable file ranges of its own.
        stage = "checkpoint" if shell_observations >= REVIEW_INTERVAL else "execute"
        return {"stage":stage,"trigger":"evidence_review", "observations":observations,
                "recent":len(recent),"covered":sum(recent),"allow_inspection":empty_inspections < 2}
    if empty_inspections >= 2:
        # A non-discovery operation can end the chosen action without adding new evidence.
        # Keep the normal menu while preserving the limit on another inspect decision.
        return {"stage":"execute", "allow_inspection":False}
    return None


def lookup_progress(rows, assigned, siblings, verified_reads=(), active_turn=None):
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
    control = lookup_control(rows, verified_reads, active_turn)
    return {**({"lookup_control":control} if control else {}), "completed_lookups":len(queries),
            "completed_edits":sum(r["name"] in EDIT_TOOLS and r["status"] == "completed"
                                  and r.get("result",{}).get("status") in ("added","modified") for r in rows),
            "recent_lookups":len(recent), "scope_counts":counts, "recent_paths":list(paths)[-4:],
            "same_query_and_result_repeats":repeated}


def recovery_progress(binding, actor, thread, turn, number):
    """Use only the host's public progress projection of the exact prior native turn."""
    if (not isinstance(binding, dict) or type(binding.get("number")) is not int
            or (binding.get("session"), binding.get("thread"), binding.get("turn"), binding["number"])
            != (actor, thread, turn, number) or not isinstance(binding.get("notes"), list)):
        return []
    return [note.strip()[:600] for note in binding["notes"][-3:] if isinstance(note, str) and note.strip()]


def previous_read_evidence(sources, workspace, turn, budget):
    """Carry only exact lines from completed reads of the bound predecessor and a still-current file."""
    if not turn or budget < 1024:
        return None
    candidates = []
    for src in sorted(sources,key=lambda s:s["path"]):
        pages = [p for p in src["pages"] if p["turn"] == turn and p.get("read_digest")]
        if pages and current_file_version(workspace, src["path"]) == src["version"]:
            candidates.append((src, pages))
            if len(candidates) == 64:
                break
    files = []
    left = budget - 256
    for i, (src,pages) in enumerate(candidates):
        quota = left // (len(candidates)-i)
        if quota < 256:
            continue
        # Allocate fairly across verified files and return exact contiguous blocks only.
        chunks = retained_source(pages, quota, max_lines=min(1000,max(48,quota//8)))
        entry = {"path":src["path"],"version":src["version"],"blocks":[[x["start_line"],x["text"]] for x in chunks]}
        size = len(json.dumps(entry,ensure_ascii=False).encode("utf8"))+1
        # JSON quoting and the file metadata also count. Keep whole source lines when
        # the encoded entry crosses its share instead of dropping the last file.
        while entry["blocks"] and size > quota:
            block = entry["blocks"][-1]
            head, sep, tail = block[1].rpartition("\n")
            if sep:
                block[1] = head
                size -= len(json.dumps(tail,ensure_ascii=False).encode("utf8"))
            else:
                entry["blocks"].pop()
                size = len(json.dumps(entry,ensure_ascii=False).encode("utf8"))+1
        if entry["blocks"] and size <= left:
            files.append(entry)
            left -= size
    return {"turn":turn,"files":files,"verified_files":len(candidates)} if files else None


def tool_progress(profile, project, actor, thread, number, revision, assigned, siblings,
                  requested_read=None, active_turn=None, previous_turn=None, recovery_bytes=0,
                  review_recovery=False, verification=False, output_context=None):
    ticket_dir = profile / "workspaces" / digest(project.encode()) / "tickets" / str(number)
    result = {"edits": [], "reads": [], "last_build": None, "pending": [], "last_failure": None}
    identity_path = ticket_dir / "identity.json"
    if os.path.lexists(ticket_dir / "imports.json"):
        raise ValueError("工单目录含旧导入状态，已停止重投并保留原件。")
    if not os.path.lexists(identity_path):
        return result, {}
    identity = json.loads(read_state_bytes(identity_path),object_pairs_hook=unique_fields)
    if (not isinstance(identity,dict) or "group" in identity
            or not isinstance(identity.get("projectRoot"),str) or not os.path.isabs(identity["projectRoot"])):
        raise ValueError("工单缺少有效的真实项目绑定，已停止重投并保留 identity.json。")
    workspace = io_path(identity["projectRoot"])
    ctx = output_context or {}
    if (".." in workspace.parts or workspace.is_relative_to(ticket_dir.parents[1])
            or ctx.get("workspace_mode","project") != "project"
            or "project_root" in ctx and ctx["project_root"] != identity["projectRoot"]):
        raise ValueError("工单工作区与当前项目绑定不一致，已停止重投。")
    if (not isinstance(identity.get("workspaceId"),str) or not identity["workspaceId"]
            or type(identity.get("number")) is not int
            or (identity.get("actorId"), identity.get("projectId"), identity.get("number")) != (actor, project, number)):
        return result, {}
    selected = receipt_rows(profile,ticket_dir,{"project":project,"session":actor,"number":number,
                                               "revision":revision,"workspaceId":identity["workspaceId"]})
    if selected is None:
        result["receipt_evidence_unavailable"] = True
        return result, {}
    rows = []
    submitted = {}
    for row in selected:
        if "output_root" in row:
            prefix = ctx.get("ticket_output_directory")
            if (verification or ctx.get("workspace_mode") != "project"
                    or ctx.get("isolated_executor") is not True
                    or not isinstance(prefix,str) or not (prefix == "@output" or prefix.startswith("@output/"))
                    or not row["path"].startswith(prefix+"/")
                    or row["output_root"] + prefix[len("@output"):] != ctx.get("output_directory")
                    or ctx.get("output_filename") and row["path"] != prefix+"/"+ctx["output_filename"]):
                continue
        if ((row.get("session"), row.get("thread"), row.get("ticketNumber"), row.get("ticketRevision"), row.get("workspaceId")) ==
                (actor, thread, number, revision, identity["workspaceId"])
                and all(type(row[k]) is int for k in ("ticketNumber","ticketRevision","startedMs"))
                and isinstance(row.get("cwd"),str) and Path(row["cwd"]).is_absolute() and io_path(row["cwd"]) == workspace):
            if active_turn and row["turn"] == active_turn:
                submitted[row["call_id"]] = row.get("process")
            if not row.get("identity_only"):
                rows.append(row)
    rows.sort(key=lambda r:(r["startedMs"], r["call_id"]))
    edits, recent_reads, pending = {}, {}, {}
    lookups = {}
    drafts = {}
    previous_sources = {}
    previous_root = None
    # Private dispatch evidence, never part of work_state. A compacted native
    # input may no longer contain the earlier calls from this very turn.
    executions, written, reused, not_started = {}, set(), set(), set()
    build_failures, passed_targets = {}, set()
    failure_history = deque(maxlen=16)
    candidate = None
    change = None
    for row in rows:
        key, name, status, path = (row[k] for k in ("call_id","name","status","path"))
        if row.get("draft"):
            drafts[path] = row["draft"]
        entry = {"call_id":key, "tool":name, "status":status}
        if path:
            entry["path"] = path
        body = row.get("result", {})
        if previous_turn and row["turn"] == previous_turn and row.get("root_inventory"):
            previous_root = row["root_inventory"]
        if (previous_turn and recovery_bytes and row["turn"] == previous_turn
                and name == "ticket_read_file" and status == "completed" and row.get("read_digest")):
            # Mutable edit/build evidence below is invalidated by opaque commands. Historical
            # read receipts are independently reusable only after matching the file's live hash.
            version = body.get("version")
            src = previous_sources.setdefault((path,version), {"path":path,"version":version,"pages":[]})
            src["pages"].append(row)
        if row.get("not_started"):
            if active_turn and row["turn"] == active_turn:
                not_started.add(key)
            # A failed preflight may have a diagnostic, but no execution,
            # workspace mutation or new verification obligation.
            if status == "failed":
                result["last_failure"] = {**entry,"started":False,**(row.get("failure") or {"code":"not_started"})}
            continue
        build_receipt = (name in BUILD_TOOLS and body.get("kind") == "build"
                         and type(body.get("exit_code")) is int)
        version = body.get("candidate_version")
        candidate_matches = (build_receipt and isinstance(version,str) and re.fullmatch("[a-f0-9]{64}",version) is not None
                             and row.get("process_candidate",version) == version)
        # A read-only command can still observe a newer project snapshot. Its
        # executor-supplied identity supersedes the last build's source view.
        observed = row.get("process_candidate",version if candidate_matches else None)
        if observed and candidate != observed:
            passed_targets.clear()
            candidate = observed
            if result["last_build"]:
                result["last_build"]["current"] = False
        if active_turn and row["turn"] == active_turn:
            if status in ("completed","failed") and candidate_matches:
                executions[key] = row["startedMs"]
                if (status == "completed" and body.get("reused") is True and body.get("evidence_kind") == "prior_success"
                        and row.get("process_candidate") and row["process_candidate"] == body.get("candidate_version")):
                    reused.add(key)
            if (status in ("completed","failed") and name in COMMAND_TOOLS
                    and row.get("workspace_changed") is False):
                executions[key] = row["startedMs"]
            if status == "completed" and name in EDIT_TOOLS and body.get("ok") is True:
                written.add(path.casefold())
                if row.get("committed_edit") and "output_root" not in row:
                    change = row["startedMs"],path,body["version"]
        shell_may_change = name in COMMAND_TOOLS and row.get("workspace_changed") is not False
        mutation = shell_may_change or name in EDIT_TOOLS and (
            status != "failed" and body.get("status") != "unchanged")
        if result["last_build"] and mutation:
            result["last_build"]["current"] = False
        if shell_may_change:
            recent_reads.clear()
            for edit in edits.values():
                edit["current"] = False
        if mutation:
            lookups.clear()
            passed_targets.clear()
            candidate = None
        if status == "unknown" and name in EDIT_TOOLS and path:
            # The process died between staging and the final receipt. The file
            # may already be updated. Do not offer an earlier draft for replay.
            pending[("write",path)] = {**entry,"outcome":"confirm_before_retry" if "output_root" in row
                                       else "read_current_file_before_retry"}
            if path in edits:
                edits[path]["current"] = False
            drafts.pop(path,None)
            recent_reads.pop(path,None)
            continue
        operation = row["operation"]
        if name in PROCESS_TOOLS:
            # Keep the existing warning until a real success for this exact
            # target and candidate. A stopped process is safe to recheck on
            # another turn. A lost supervisor or active writer is not.
            operation = (process_target(row["process"],assigned),row.get("process_candidate"))
        executed = (candidate_matches and status == "completed"
                    and body["exit_code"] == 0 and body.get("ok") is True
                    and body.get("evidence_kind") == "executed" and body.get("reused") is False
                    and body.get("original_call_id") == key
                    and (body.get("mode") != "test" or body.get("source_read_only") is True))
        if status == "cancelled" and name not in PROCESS_TOOLS:
            # Cancelled reads/staging do not publish workspace changes. A
            # stopped edit may still offer its retained draft above.
            continue
        if status in ("running", "cancelled", "unknown"):
            stopped = status == "cancelled" and name in PROCESS_TOOLS
            if stopped and row.get("process_candidate"):
                entry["candidate_version"] = row["process_candidate"]
            if status == "unknown" and name in PROCESS_TOOLS:
                slot = ("unknown",operation)
            else:
                slot = ("cancelled",operation) if status == "cancelled" else (row["turn"],key,status)
            pending[slot] = {**entry,"outcome":"recheck" if stopped else "confirm_before_retry"}
            continue
        if (status == "completed" and row.get("process_candidate")
                and (executed or name in COMMAND_TOOLS and row.get("workspace_changed") is False)):
            pending.pop(("cancelled",operation),None)
            pending.pop(("unknown",operation),None)
        if build_receipt:
            # History is per candidate. Only an actual run of the same target
            # on the current generation can release its previous failures.
            target = {k:body.get(k) for k in ("system","cwd")}
            target["mode"] = body.get("mode","default")
            identified = candidate_matches and all(isinstance(value,str) and value for value in target.values())
            target_key = tuple(target.values()) if identified else (row["turn"],key)
            if status == "failed" or body["exit_code"] != 0:
                failure = {**entry, **target,"candidate_version":version, **(row.get("failure") or {"exit_code":body["exit_code"]})}
                build_failures.pop(target_key,None)
                build_failures[target_key] = failure
                failure_history.append(failure)
                passed_targets.discard(target_key)
                result["last_failure"] = failure
            elif identified and executed:
                passed_targets.add(target_key)
        elif status == "failed":
            result["last_failure"] = {**entry, **(row.get("failure") or {"code":"tool_failed"})}
        elif status == "completed" and result["last_failure"]:
            failed = result["last_failure"]
            if name not in BUILD_TOOLS and (name,path) == (failed["tool"],failed.get("path","")):
                result["last_failure"] = None
        if name in EDIT_TOOLS and status == "completed" and body.get("ok") is True and path:
            pending.pop(("write",path),None)
            if row.get("used_draft") and row["used_draft"] == drafts.get(path,{}).get("draft_id"):
                if result["last_failure"] and result["last_failure"].get("path")==path:
                    result["last_failure"] = None
                drafts.pop(path,None)
            if body.get("status") != "unchanged":
                edits.pop(path,None)
                edits[path] = {**entry,"version":body.get("version"),"change":body.get("status"),"current":True}
                if "output_path" in row:
                    # A creation receipt proves the recorded save, not the
                    # current bytes. The host checks those again at delivery.
                    edits[path].update(output_path=row["output_path"],current=False)
                recent_reads.pop(path,None)
        elif name == "ticket_read_file" and status == "completed" and path and body.get("ok") is True:
            if body.get("version"):
                pending.pop(("write",path),None)
            previous = recent_reads.pop(path,None) or {}
            pages = previous.get("pages", [])
            if previous.get("version") != body.get("version"):
                pages = []
            if row.get("read_digest"):
                pages.append(row)
            recent_reads[path] = {**entry, "version":body.get("version"), "pages":pages}
            if path in edits:
                edits[path]["current"] = edits[path]["version"] == body.get("version")
        elif build_receipt:
            result["last_build"] = {**entry,"exit_code":body["exit_code"], "candidate_version":body.get("candidate_version"),
                                    "current": candidate_matches}
            result["last_build"]["mode"] = body.get("mode","default")
            if verification and (body.get("source_read_only") is not True or body.get("mode") != "test"
                                 or body.get("system") not in ("go","cmake") or body.get("reused") is not False):
                result["last_build"]["current"] = False
            if row.get("diagnostics"):
                result["last_build"]["diagnostics"] = row["diagnostics"]
            for k in ("system","cwd","artifact_path","reused","original_call_id","source_read_only"):
                if k in body:
                    result["last_build"][k] = body[k]
        if name in DISCOVERY_TOOLS and status == "completed" and body.get("ok") and row.get("observation"):
            if row.get("lookup"):
                lookups.pop(row["operation"],None)
                lookups[row["operation"]] = {**entry, **row["lookup"]}

    if failure_history:
        result["build_failure_history"] = list(failure_history)
        unresolved = [failure for target,failure in build_failures.items() if target not in passed_targets]
        if unresolved:
            result["unresolved_build_failures"] = unresolved[-16:]
            result["unresolved_build_count"] = len(unresolved)
        if result["last_failure"] is None or result["last_failure"]["tool"] in BUILD_TOOLS:
            result["last_failure"] = unresolved[-1] if unresolved else None
    # A receipt proves a past write. Confirm current bytes separately, even
    # for a build invalidation witness outside the visible edit window.
    displayed = list(edits.values())[-16:]
    paths = {edit["path"] for edit in displayed}
    if change:
        paths.add(change[1])
    for path in paths:
        edit = edits.get(path)
        if edit and edit["current"] and "output_path" not in edit:
            actual = current_file_version(workspace,path)
            edit["current"] = actual is not None and actual == edit["version"]
            if actual is None:
                edit["current_unknown"] = True
    kept = []
    requested_path = requested_read[0] if requested_read else None
    sources = list(recent_reads.values())
    if previous_turn and not requested_read:
        carried = previous_read_evidence(previous_sources.values(),workspace,previous_turn,recovery_bytes)
        if carried:
            if previous_root and len(json.dumps(previous_root,ensure_ascii=False).encode("utf8")) <= 4096:
                carried["root_listing_at_time_of_read"] = previous_root
            result["previous_read_evidence"] = carried
    if requested_path:
        sources.sort(key=lambda source:source["path"] == requested_path)
    for source in sources[-8:]:
        pages = source.pop("pages")
        if not pages or not source["version"] or current_file_version(workspace, source["path"]) != source["version"]:
            continue
        # Headers are bound to the enumerated receipt generation. Only the few
        # pages selected by retained_source need their original bytes reopened
        # and checked against read_digest. The live file hash is checked above.
        confirmed = pages
        source["call_id"] = confirmed[-1]["call_id"]
        ranges = merge_ranges(row["read_range"] for row in confirmed if "read_range" in row)
        source["observed_ranges"] = ranges[-8:]
        if len(ranges) > 8:
            source["omitted_range_count"] = len(ranges) - 8
        # Count distinct durable pages, including overlapping pages with different request sizes.
        events, eof, empty, deliveries = {}, set(), [], {}
        for row in confirmed:
            if "page_digest" in row:
                request = row["read_start"], row["read_start"]+row["read_count"]-1
                original, count = deliveries.pop(request,(row["page_digest"],0))
                # Inconsistent deliveries of the same request cannot establish an exact repeated page.
                deliveries[request] = (original,count+1 if original == row["page_digest"] and count >= 0 else -1)
            for a,b in row.get("verified_read_ranges", ()):
                events[a] = events.get(a,0) + 1
                events[b+1] = events.get(b+1,0) - 1
            if row.get("read_next") == 0:
                if "read_range" in row:
                    eof.add(row["read_range"][1])
                else:
                    empty.append(row["read_start"])
        coverage, repeats = 0, []
        for n,delta in sorted(events.items()):
            if coverage < 2 <= coverage+delta:
                start = n
            if coverage >= 2 > coverage+delta:
                repeats.append([start,n-1])
            coverage += delta
        known_line = max((row.get("read_next",0) for row in confirmed),default=0)
        if ranges:
            known_line = max(known_line,ranges[-1][1])
        if len(eof) == 1 and min(eof) >= known_line:
            source["eof_line"] = min(eof)
        empty = sorted(n for n in empty if n > known_line)
        if len(empty) >= 2:
            source["empty_from"] = empty[1]
        repeated_pages = [list(request) for request,(_,count) in deliveries.items() if count >= 2]
        latest = confirmed[-1]
        if requested_read is None and latest is rows[-1] and "verified_read_ranges" in latest:
            full_lines = latest["verified_read_ranges"]
            repeated = full_lines and all(any(c <= a and b <= d for c,d in repeats) for a,b in full_lines)
            repeated_empty = (not latest.get("read_range") and latest["read_next"] == 0 and
                              "empty_from" in source and latest["read_start"] >= source["empty_from"])
            latest_request = [latest["read_start"], latest["read_start"]+latest["read_count"]-1]
            if repeated or repeated_empty or latest_request in repeated_pages:
                requested_read = source["path"], latest["read_start"], latest["read_start"]+latest["read_count"]-1
                requested_path = source["path"]
        if requested_read and source["path"] == requested_path:
            lo, hi = requested_read[1:]
            end = min(hi,source.get("eof_line",hi),source.get("empty_from",hi+1)-1)
            # The relay forwards only this turn's native receipts. A historical
            # replay must not exhaust the first read in a newly resumed turn.
            if active_turn:
                active_pages = [r for r in confirmed if r["turn"] == active_turn and "verified_read_ranges" in r]
                active_ranges = merge_ranges(span for r in active_pages for span in r["verified_read_ranges"])
                source["available_this_turn"] = (
                    any(r["read_start"] == lo and r["read_count"] == hi-lo+1 for r in active_pages)
                    or any(a <= lo <= end <= b for a,b in active_ranges)
                    or any(r["read_next"] == 0 and lo > r.get("read_range",[0,r["read_start"]-1])[1]
                           and lo >= r["read_start"] for r in active_pages))
            repeats.sort(key=lambda span:(span[0] <= end and lo <= span[1], span[0] <= lo and end <= span[1]))
            repeated_pages.sort(key=lambda span:span == [lo,hi])
        if repeats:
            source["replayed_ranges"] = sorted(repeats[-8:])
        if repeated_pages:
            source["replayed_pages"] = repeated_pages[-8:]
        kept.append((source, confirmed))
    # Retain code even after native compaction/recovery erased the preceding tool pairs.
    # Give owned files first claim on four excerpt slots, then most recently read dependencies.
    def priority(pair):
        path = pair[0]["path"]
        return path == requested_path, any(d == "." or path == d or path.startswith(d + "/") for d in assigned)
    locations = {}
    for lookup in reversed(list(lookups.values())[-8:]):
        for hit in lookup["sample"]:
            if type(hit.get("line")) is int:
                locations.setdefault(hit["path"],[]).append(hit["line"])
    for source, pages in sorted(reversed(kept), key=priority, reverse=True)[:4]:
        wanted = requested_read[1:] if source["path"] == requested_path else None
        excerpts = retained_source(pages, 960, locations.get(source["path"], ()), wanted)
        source["exact_excerpts"] = excerpts
        if wanted:
            source["requested_range"] = list(wanted)
            source["missing_ranges"] = missing_read_ranges(source, excerpts)
    blocking = sum(entry["outcome"] != "recheck" for entry in pending.values())
    result.update(saved_drafts=list(drafts.values())[-16:], workspace_id=identity["workspaceId"], edits=displayed,
                  reads=[source for source, _ in kept], edited_path_count=len(edits),
                  pending=list(pending.values())[-12:], pending_count=len(pending), blocking_pending_count=blocking)
    if lookups:
        result["recent_discovery_pages"] = list(lookups.values())[-3:]
    result["activity"] = lookup_progress(rows, assigned, siblings, result["reads"], active_turn)
    recovered = result.get("previous_read_evidence",{}).get("files",[])
    if review_recovery and recovered and not pending and not drafts:
        # Repeated recoveries of a sizeable investigation should start with a decision,
        # not another unbounded tour. The executor may identify a missing fact or action.
        selected = [r for r in rows if r["turn"] == active_turn and r["status"]=="completed"]
        decisions = [i for i,r in enumerate(selected) if r["name"]=="ticket_checkpoint" and r.get("decision")]
        after = selected[decisions[-1]+1:] if decisions else selected
        previous_reads = sum(r["turn"]==previous_turn and bool(r.get("read_digest")) for r in rows)
        control = result["activity"].get("lookup_control") or {}
        if (previous_reads >= REVIEW_INTERVAL and len(recovered)>=4 and
            (not selected or (control.get("stage") in (None,"execute") and
             sum(r["name"] in DISCOVERY_TOOLS for r in after)>=REVIEW_INTERVAL))):
            result["activity"]["lookup_control"] = {"stage":"recovery_review","allow_inspection":True}
    build = result.get("last_build")
    waiting = [s["number"] for s in siblings if s.get("status") == "accepted"
               and s.get("phase") in ("queued","waiting","starting")]
    if (waiting and edits and rows and not pending and rows[-1]["turn"] == active_turn
            and build and build["current"] and build["exit_code"] == 0
            and not build.get("reused") and rows[-1]["call_id"] == build["call_id"]):
        # One green build may be an intermediate step. Distinct green candidates for
        # the same target while another owner waits warrant an explicit handoff decision.
        target = tuple(build.get(k) for k in ("system","cwd","mode"))
        versions = {b["candidate_version"] for row in rows if row["name"] in BUILD_TOOLS
                    and row["status"] == "completed" and (b := row.get("result", {})).get("candidate_version")
                    and b.get("exit_code") == 0 and not b.get("reused")
                    and (b.get("system"),b.get("cwd"),b.get("mode","default")) == target}
        if len(versions) > 1:
            result["activity"]["lookup_control"] = {"stage":"checkpoint", "trigger":"handoff",
                "build_call_id":build["call_id"], "waiting_for_slot":waiting[:16], "allow_inspection":True}
    private = {"submitted":submitted,"written":written,"reused":reused,"not_started":not_started}
    if executions and change and not blocking:
        when,path,version = change
        if edits.get(path,{}).get("current"):
            private["rebuild"] = {key for key,started in executions.items() if started < when}
            private["changed_source"] = workspace,path,version
    return result, private


def sibling_header(path, stamp, expected=None):
    # Optional sibling records can be large and can disappear independently.
    # Keep only the join key and the summary, never notes or event histories.
    try:
        other = state_file(path)
        if (not isinstance(other, dict) or other.get("parentNumber")
                or type(other.get("number")) is not int or other["number"] < 1 or path.name != f'{other["number"]}.json'
                or not isinstance(other.get("responder"),str) or not isinstance(other.get("title"),str)):
            return None
        events = other.get("events")
        if not isinstance(events,list) or not events or not isinstance(events[-1],dict):
            return None
        return {"project":other.get("project"), "requester":other.get("requester"), "number":other["number"],
                "responder":other["responder"], "title":other["title"], "revision":len(events),
                "origin":digest(json.dumps(other.get("origin"),sort_keys=True).encode()), "action":events[-1].get("action")}
    except (OSError, ValueError, RecursionError):
        return None


def sibling_assignments(profile, ticket, context, jobs, excluded):
    origin = ticket.get("origin", {})
    if not origin.get("thread") or not origin.get("turn") or ticket.get("parentNumber"):
        return []
    sessions = {member["id"]:member for member in context.get("callable_sessions", [])}
    latest = {job["number"]:job for job in jobs}
    status = {"create":"open","accept":"accepted","deliver":"delivered","sign":"signed","return":"returned","reopen":"returned","withdraw":"withdrawn"}
    siblings = []
    origin_key = digest(json.dumps(origin,sort_keys=True).encode())
    skip = {*excluded, f'{ticket["number"]}.json'}
    binding = {"project":ticket["project"], "requester":ticket["requester"],
               "thread":origin["thread"], "turn":origin["turn"]}
    key = digest(json.dumps(list(binding.values()),ensure_ascii=False,separators=(",",":")).encode())
    path = profile / "collaboration-origins" / (key + ".json")
    page,stamp = manifest(path,binding,"numbers")
    numbers = page["numbers"] if page is not None else None
    if (not numbers or any(type(n) is not int or n <= 0 for n in numbers)
            or len(set(numbers)) != len(numbers) or ticket["number"] not in numbers):
        return []
    refs = {str(n):None for n in numbers if f"{n}.json" not in skip}
    candidates = _siblings.select(profile / "collaborations",refs,sibling_header)
    if HeaderIndex.stamp(path) != stamp:
        return []
    for other in candidates:
        if (other["origin"] != origin_key or other["project"] != ticket["project"]
                or other["requester"] != ticket["requester"]):
            continue
        member = sessions.get(other["responder"])
        if not member or not isinstance(other["action"],str) or other["action"] not in status:
            continue
        entry = {"number":other["number"], "title":other["title"], "owner":member["id"], "owner_name":member["name"],
                 "directories":member.get("relative_directories",[]), "status":status[other["action"]]}
        scheduled = latest.get(other["number"],{})
        if scheduled.get("revision") == other["revision"]:
            entry["phase"] = scheduled.get("phase")
        siblings.append(entry)
    return sorted(siblings,key=lambda item:item["number"])


def terminal_receipt(index, profile, actor, project, thread, turn, boundary, items, excluded):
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
                or number < 1 or revision < 1 or f"{number}.json" in excluded):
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
                    or call.get("status","completed")!="completed" or call.get("namespace") not in (None,"")
                    or call.get("name","") != "collaboration_request"):
                continue
            op = json.dumps([actor,thread,prior_turn,key], ensure_ascii=False, separators=(",",":")).encode()
            if event.get("operation") != "dynamic:" + digest(op):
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


def work_context(profile, context, thread, turn, boundary, items=(), requested_read=None):
    profile = io_path(profile)
    actor, project = context["agent_id"], context["project_id"]
    if actor != context["session_id"] or not context.get("isolated_work_order"):
        return None, {}
    index = state_file(profile / "collaboration-dispatch.json")
    quarantine = state_file(profile / "collaboration-quarantine.json")
    excluded = set(quarantine.get("files", ()))
    excluded.update(f"{n}.json" for n in quarantine.get("numbers", ()))
    acknowledgement = terminal_receipt(index,profile,actor,project,thread,turn,boundary,items,excluded)
    if acknowledgement:
        return acknowledgement, {}
    jobs = index.get("jobs", [])
    for job in jobs:
        if job.get("owner") != actor or not job.get("eventId"):
            continue
        number, rev, kind = job["number"], job["revision"], job["kind"]
        if (type(number) is not int or number <= 0 or type(rev) is not int or rev <= 0
                or kind not in ("execute","review") or f"{number}.json" in excluded):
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
        # The host publishes only the projection for this revision. Do not copy
        # private call IDs, archived plans or a future repair into an older turn.
        workflow = ticket.get("workflowSummary")
        verification = verification_only(context,ticket.get("workflow"),workflow)
        if len(events) == rev:
            if isinstance(workflow, dict):
                if "delivery_contract" in workflow:
                    # Publish it once, with the assignment it governs. Never take
                    # a contract from a tool proposal or a different revision.
                    workflow = dict(workflow)
                    if (type(workflow.get("revision")) is not int or workflow["revision"] != rev
                            or not isinstance(workflow["delivery_contract"],dict)):
                        raise ValueError("无法核实本修订的交付要求。")
                    assignment["delivery_contract"] = workflow.pop("delivery_contract")
                state["workflow"] = workflow
            if verification:
                state["workflow"] = {**(workflow or {}),"verificationOnly":True}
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
            if job.get("outputLimitRecoveryTurn") == job["resumedFrom"]:
                source_turn = job["resumedFrom"]
                notes = recovery_progress(context.get("recovery_progress"), actor, thread, source_turn, number)
                state["output_limit_recovery"] = {"public_progress":notes}
        delivery = next((e for e in reversed(exact) if e["action"] == "deliver"), None)
        if delivery:
            state["delivery"] = {"snapshot":delivery.get("snapshot"), "files":delivery.get("paths",[]),
                                 "submitted_by":delivery.get("actor"), "note":delivery.get("note"),
                                 "version":sum(e["action"]=="deliver" for e in exact)}
        private = {}
        if kind == "execute" and len(events) == rev:
            siblings = sibling_assignments(profile,ticket,context,jobs,excluded)
            if siblings:
                state["sibling_assignments"] = siblings[:16]
                state["sibling_count"] = len(siblings)
            progress, private = tool_progress(profile,project,actor,thread,number,rev,context.get("relative_directories",[]),
                                             siblings,requested_read,active_turn=job.get("turn") or turn,
                                             previous_turn=job.get("resumedFrom"), recovery_bytes=context.get("_recovery_bytes",8192),
                                             review_recovery=len(set(job.get("continuedTurns",[])))>=2,
                                             verification=verification,output_context=context)
            state.update(progress)
        return state, private
    return None, {}
