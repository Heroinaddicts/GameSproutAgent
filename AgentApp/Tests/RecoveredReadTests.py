"""Replay a native work order after restart and inspect what the model can actually read."""
import json
from pathlib import Path
import sys
import tempfile
import threading
from http.server import ThreadingHTTPServer

from BudgetRelayTests import Backend, CHECKPOINT_TOOL, agent_facts, read_facts, request, ticket_call_policy
from TicketWorkStateTests import ReceiptManifest, digest, fixture_path, relay_process, save


def work_state(sent):
    frame, = (item for item in sent["input"] if item.get("role") == "user" and
              isinstance(item.get("content"), list) and
              item["content"][0].get("text", "").startswith("<agent_runtime_context>"))
    return read_facts(frame)["work_state"]


def menu(sent):
    return {tool["name"]: tool for group in sent["tools"]
            for tool in (group["tools"] if group["type"] == "namespace" else [group])}


def visible_lines(sent, source, call_id):
    lines = {}
    for block in source["exact_excerpts"]:
        numbers = range(block["start_line"], block["end_line"]+1)
        text = block["text"].split("\n")
        assert len(text) == len(numbers), block
        lines.update(zip(numbers, text))
    for item in sent["input"]:
        if item.get("type") != "function_call_output" or item.get("call_id") != call_id:
            continue
        parts = item["output"]
        for part in parts if isinstance(parts, list) else [{"text": parts}]:
            try:
                result = json.loads(part["text"])
            except ValueError:
                continue
            if isinstance(result, dict) and (result.get("path"), result.get("version")) == (source["path"], source["version"]):
                lines.update((r["number"], r["text"]) for r in result["lines"] if r["truncated"] is False)
    return lines


def tool_call(key, name, args):
    return {"type": "function_call", "name": name,
            "call_id": key, "arguments": json.dumps(args)}


class RecoveryBackend(ThreadingHTTPServer):
    @property
    def output(self):
        return [self.reply(self.forwarded[-1])] if callable(self.reply) else self.reply

    @output.setter
    def output(self, reply):
        self.reply = reply


class RecoveredReadFixture:
    def __init__(self, root, backend):
        self.root, self.backend = root, backend
        self.actor, self.thread, self.project = "inventory", "inventory-thread", "read-demo"
        self.revision, self.clock = 2, 0
        private = root / "workspaces" / digest(self.project.encode()) / "tickets/1"
        self.workspace = root / "inventory-project"
        self.manifest = ReceiptManifest(root,self.project,self.actor,1,self.revision,"inventory-workspace")
        self.path = "src/ledger.cpp"
        self.lines = [f"    int ledger_entry_{n:03d} = account_{n:03d}.amount;" for n in range(1, 261)]
        source = fixture_path(self.workspace / self.path)
        source.parent.mkdir(parents=True)
        source.write_bytes(("\n".join(self.lines) + "\n").encode())
        self.version = digest(source.read_bytes())
        self.job = {"number": 1, "owner": self.actor, "kind": "execute", "phase": "running"}
        self.ticket = {"project": self.project, "number": 1, "requester": "lead", "responder": self.actor,
                       "title": "Inventory ledger declarations", "acceptance": "Locate the declared accounts.",
                       "events": [{"action": "create"}, {"action": "accept"}]}
        facts = dict(agent_facts(self.actor, self.project), agent_role="component_lead", session_id=self.actor,
                     relative_directories=["src"], isolated_executor=True, isolated_work_order=True,
                     ticket_call_policy=ticket_call_policy())
        save(root / "budget/policy.json", {"version": 2, "executionPolicy": {"version": 1, "mode": "serial"},
             "agents": {self.actor: {"thread": self.thread, "project": self.project,
             "target": 65536, "pinnedContext": facts}}, "projectSessions": {self.project: [{"id": self.actor}]}})
        save(private / "identity.json", {"projectId": self.project, "actorId": self.actor,
                                        "number": 1, "workspaceId": "inventory-workspace", "projectRoot":str(self.workspace)})
        self.dispatch("morning")

    def dispatch(self, turn, resumed_from=None):
        if self.manifest.header["revision"] != self.revision:
            self.manifest = ReceiptManifest(self.root,self.project,self.actor,1,self.revision,"inventory-workspace")
        self.job.update(turn=turn, revision=self.revision, eventId="event-" + turn, resumedFrom=resumed_from or "")
        save(self.root / "collaboration-dispatch.json", {"version": 1, "turns": [], "jobs": [self.job]})
        save(self.root / "collaborations/1.json", self.ticket)

    def opening(self, turn):
        boundary = {"event_id": self.job["eventId"], "kind": "execute", "project": self.project,
                    "number": 1, "revision": self.revision, "responder": self.actor, "requester": "lead"}
        if self.job.get("resumedFrom"):
            boundary.update(reconcile=True, resumed_from=self.job["resumedFrom"])
        return [{"type": "function_call_output", "name": "gamesprout_collaboration_event",
                 "output": json.dumps(boundary), "internal_chat_message_metadata_passthrough": {"turn_id": turn}},
                tool_call("inbox-" + turn, "collaboration_inbox", {"number": 1}),
                {"type": "function_call_output", "call_id": "inbox-" + turn, "output": "Received ticket 1."}]

    def receipt(self, key, turn, name, args, result, **overrides):
        self.clock += 1
        row = {"session": self.actor, "thread": self.thread, "turn": turn, "id": key, "name": name, "args": args,
               "ticketNumber": 1, "ticketRevision": self.revision, "workspaceId": "inventory-workspace",
               "cwd": str(self.workspace), "ticketDirectory": str(self.manifest.path.parent), "startedMs": self.clock,
               "status": "completed", "output": json.dumps(result), **overrides}
        filename = digest("\0".join(row[k] for k in ("thread", "turn", "id")).encode()) + ".json"
        path = self.root / "project-tool-runs" / digest(row["session"].encode()) / filename
        return path, row

    def record(self, key, turn, name, args, result, *, publish=True, **overrides):
        path, row = self.receipt(key, turn, name, args, result, **overrides)
        save(path, row)
        self.manifest.add(path, publish)
        return [tool_call(key, name, args), {"type": "function_call_output", "call_id": key, "output": [
            {"type": "input_text", "text": "Wall time: 0.01 seconds\nOutput:"},
            {"type": "input_text", "text": json.dumps(result)}]}]

    def read(self, key, turn, start, end):
        data = fixture_path(self.workspace / self.path).read_bytes()
        lines = data.decode().splitlines()
        assert 1 <= start <= end <= len(lines) and end-start < 200
        args = {"path": self.path, "start_line": start, "line_count": end-start+1}
        return self.record(key, turn, "ticket_read_file", args, {
            "ok": True, "path": self.path, "version": digest(data),
            "next_line": end+1 if end < len(lines) else 0,
            "lines": [{"number": n, "text": lines[n-1], "truncated": False} for n in range(start, end+1)]})

    def payload(self, turn, items):
        functions = [{"type": "function", "name": name} for name in
                     ("collaboration_inbox", "ticket_apply_patch", "ticket_build",
                      "ticket_find_files", "ticket_list_directory", "ticket_search_text")]
        positive = {"type": "integer", "minimum": 1}
        text = {"type": "string"}
        functions.append({"type": "function", "name": "ticket_read_file", "parameters": {"type": "object",
            "properties": {"path": text, "start_line": {**positive, "maximum": 8*1024*1024},
                           "line_count": positive}, "required": ["path"], "additionalProperties": False}})
        functions.append({"type": "function", "name": "collaboration_request", "parameters": {"type": "object",
            "properties": {"action": {**text, "enum": ["create", "deliver", "return", "sign", "reopen", "withdraw", "ack"]},
                           "number": positive, "revision": positive, "delivery_version": positive, "peer": text,
                           "title": text, "acceptance": text, "task_id": text, "note": text, "root": text,
                           "paths": {"type": "array", "items": text}, "path_base": {**text, "enum": ["session", "project"]}},
            "required": ["action"], "additionalProperties": False}})
        return {"model": "fixture", "input": items, "tools": [*functions, CHECKPOINT_TOOL],
                "client_metadata": {"x-codex-turn-metadata": json.dumps({"turn_id": turn})}}

    def send(self, endpoint, turn, items, reply=None):
        self.backend.output = reply if callable(reply) else [reply] if reply else []
        before = len(self.backend.forwarded)
        status, response = request(endpoint, self.payload(turn, items), self.thread)
        sent = self.backend.forwarded[-1] if len(self.backend.forwarded) > before else None
        return status, response, sent


def exercise_progress(script, root, backend):
    f = RecoveredReadFixture(root, backend)
    turn = "review"
    f.dispatch(turn)
    items = f.opening(turn)
    for i in range(16):
        items.extend(f.read(f"source-{i}", turn, 10*i+1, 10*i+10))
    with relay_process(script, root, backend) as endpoint:
        next_page = tool_call("new-page", "ticket_read_file", {"path":f.path, "start_line":161, "line_count":10})
        before = len(backend.forwarded)
        code, body, sent = f.send(endpoint, turn, items, next_page)
        assert code == 200 and body["output"] == [next_page], (code,body)
        assert len(backend.forwarded) == before+1 and sent.get("tool_choice") != "required"
        control = work_state(sent)["activity"]["lookup_control"]
        assert control["trigger"] == "evidence_review" and control["stage"] == "execute" and control["covered"] == 0
        assert {"ticket_read_file", "ticket_checkpoint", "collaboration_request"} <= menu(sent).keys()
        items.extend(f.read("new-page",turn,161,170))
        report = tool_call("done", "collaboration_request", {"action":"deliver","number":1,"revision":2,"note":"Reviewed."})
        code, body, _ = f.send(endpoint, turn, items, report)
        assert code == 200 and body["output"] == [report], (code,body)


def exercise_prior_replays(script, root, backend):
    f = RecoveredReadFixture(root, backend)
    f.read("first", "morning", 1, 80)
    f.read("again", "second", 1, 80)
    f.dispatch("third", resumed_from="second")
    items = f.opening("third")
    args = {"path":f.path, "start_line":1, "line_count":80}
    with relay_process(script, root, backend) as endpoint:
        before = len(backend.forwarded)
        read = tool_call("materialize", "ticket_read_file", args)
        code, body, sent = f.send(endpoint, "third", items, read)
        assert code == 200 and body["output"] == [read], (code,body)
        assert len(backend.forwarded) == before+1
        assert work_state(sent)["reads"][0]["replayed_pages"] == [[1,80]]
        sys.path.insert(0,str(script.parent))
        try:
            import ticket_context
            evidence = ticket_context.tool_progress(ticket_context.io_path(root),f.project,f.actor,f.thread,1,2,["src"],[],
                            active_turn="third",previous_turn="second",recovery_bytes=65536)[0]
        finally:
            sys.path.pop(0)
        remembered = evidence["previous_read_evidence"]
        assert remembered["turn"] == "second" and remembered["files"][0]["path"] == f.path
        blocks = remembered["files"][0]["blocks"]
        assert blocks and all(text == "\n".join(f.lines[start-1:start-1+len(text.split("\n"))])
                              for start,text in blocks)
        items.extend(f.read("materialize","third",1,80))
        code, body, _ = f.send(endpoint,"third",items,tool_call("duplicate","ticket_read_file",args))
        assert code == 400 and "error" in body
        # A second interval on the same file was never present in this turn.
        f.read("prior-page", "morning", 81, 160)
        f.read("prior-copy", "second", 81, 160)
        fresh = tool_call("different", "ticket_read_file", {**args,"start_line":81})
        code, body, _ = f.send(endpoint,"third",items,fresh)
        assert code == 200 and body["output"] == [fresh], (code,body)


def exercise_resume_prefix(script, root, backend):
    f = RecoveredReadFixture(root, backend)
    sys.path.insert(0, str(script.parent))
    try:
        from ticket_context import io_path, tool_progress
    finally:
        sys.path.pop(0)
    first = f.path
    f.read("former-first", "morning", 1, 40)
    f.path = "src/second.cpp"
    target = fixture_path(f.workspace / f.path)
    target.write_bytes(fixture_path(f.workspace / first).read_bytes())
    f.read("former-second", "morning", 1, 40)
    def snapshot():
        progress, _ = tool_progress(io_path(root), f.project, f.actor, f.thread, 1, 2, ["src"], [],
                                    active_turn="resume", previous_turn="morning", recovery_bytes=4096)
        return progress["previous_read_evidence"]
    original = snapshot()
    assert [x["path"] for x in original["files"]] == [first, f.path]
    f.path = first
    f.read("current-first", "resume", 41, 80)
    assert snapshot() == original
    f.record("unverified-shell", "resume", "run_isolated_command", {"command":"pwd"}, {}, status="failed")
    assert snapshot() == original
    target.write_bytes(b"changed on disk\n")
    assert [x["path"] for x in snapshot()["files"]] == [first]


def exercise_recovery_decision(script, root, backend):
    f = RecoveredReadFixture(root, backend)
    reference = fixture_path(f.workspace / f.path).read_bytes()
    for n in range(4):
        f.path = f"src/evidence{n}.cpp"
        fixture_path(f.workspace / f.path).write_bytes(reference)
        for i in range(4):
            f.read(f"prior-{n}-{i}", "prior", i*40+1, (i+1)*40)
    sys.path.insert(0,str(script.parent))
    try:
        import ticket_context, budget_guard
    finally:
        sys.path.pop(0)
    def state(enabled):
        return ticket_context.tool_progress(ticket_context.io_path(root),f.project,f.actor,f.thread,1,2,["src"],[],
            active_turn="resumed", previous_turn="prior", recovery_bytes=65536, review_recovery=enabled)[0]
    normal = state(False)["activity"].get("lookup_control",{})
    assert normal.get("stage") != "recovery_review"
    decision = state(True)["activity"]["lookup_control"]
    assert decision["stage"] == "recovery_review"
    f.dispatch("resumed","prior")
    req = f.payload("resumed",f.opening("resumed"))
    budget_guard.apply_lookup_control(req,decision,ticket={"number":1,"revision":2})
    assert set(menu(req))=={"ticket_checkpoint","collaboration_request"}
    fields = menu(req)["collaboration_request"]["parameters"]["properties"]
    assert fields["action"]["enum"] == ["deliver"] and fields["number"]["enum"] == [1]
    assert "inspect" in menu(req)["ticket_checkpoint"]["parameters"]["properties"]["next"]["enum"]
    args = {"next":"inspect","reason":"Verify the final declaration before citing it."}
    f.record("inspect-gap","resumed","ticket_checkpoint",args,{"ok":True,**args})
    assert state(True)["activity"]["lookup_control"]["decision"]["next"] == "inspect"


def exercise_mixed_resume(script, root, backend):
    """A restored inventory can revisit the root and discover several absent file types in one batch."""
    f = RecoveredReadFixture(root, backend)
    prior, turn = "morning", "resume"
    def listing(key, owner):
        return f.record(key, owner, "ticket_list_directory", {"path":"."},
                        {"ok":True, "entries":[{"path":"src", "type":"directory"}]})

    def find(key, owner, pattern):
        return f.record(key, owner, "ticket_find_files", {"pattern":pattern},
                        {"ok":True, "matches":[f.path] if pattern == "*.cpp" else [], "truncated":False})

    listing("root", prior)
    find("inventory", prior, "*.cpp")
    for i in range(14):
        f.read(f"prior-{i}", prior, 10*i+1, 10*i+10)
    f.dispatch(turn, resumed_from=prior)
    items = f.opening(turn)
    items.extend(f.read("rules-again", turn, 1, 10))
    items.extend(listing("root-again", turn))
    items.extend(find("inventory-page", turn, "ledger*.cpp"))
    items.extend(f.read("notes-again", turn, 11, 20))
    for ext in ("hpp", "ui", "cxx"):
        items.extend(find("find-"+ext, turn, "*."+ext))
    with relay_process(script, root, backend) as endpoint:
        def expect_one(owner, history, call):
            before = len(backend.forwarded)
            code, body, sent = f.send(endpoint, owner, history, call)
            control = work_state(sent)["activity"]["lookup_control"]
            assert code == 200 and body["output"] == [call], (code, body, control, sorted(menu(sent)))
            assert len(backend.forwarded) == before+1 and sent.get("tool_choice") != "required"
            assert {"ticket_read_file", "collaboration_request"} <= menu(sent).keys()
            assert "recent_discovery_pages" in sent["instructions"] and "replayed_pages" in sent["instructions"]
            return control

        read = tool_call("unseen", "ticket_read_file", {"path":f.path, "start_line":141, "line_count":10})
        control = expect_one(turn, items, read)
        assert (control["observations"],control["recent"],control["covered"]) == (21,6,2), control
        # A second resume must not require a checkpoint before the first usable read.
        owner = "resume-again"
        f.dispatch(owner, resumed_from=turn)
        history = f.opening(owner)
        expect_one(owner, history, read)
        for ext in ("hpp", "ui", "cxx"):
            history.extend(find("resume-"+ext, owner, "*."+ext))
        expect_one(owner, history, read)
        # Repeating that entire group again in the same turn really is a loop.
        for ext in ("hpp", "ui", "cxx"):
            history.extend(find("loop-"+ext, owner, "*."+ext))
        choice = tool_call("decision", "ticket_checkpoint", {"next":"inspect", "reason":"Locate the missing entry."})
        code, body, sent = f.send(endpoint, owner, history, choice)
        assert code == 200 and body["output"] == [choice] and set(menu(sent)) == {"ticket_checkpoint"}
        # If interrupted before the tool runs, a new turn must not inherit the old query streak.
        f.dispatch("interrupted", resumed_from=owner)
        owner = "interrupted"
        history = f.opening(owner)
        expect_one(owner, history, read)
        history.extend(f.read("unseen",owner,141,150))
        expect_one(owner, history, tool_call("done", "collaboration_request",
                   {"action":"deliver", "number":1, "revision":2, "note":"Verified the remaining declarations."}))


def exercise(script, root, backend):
    fixture = RecoveredReadFixture(root, backend)
    morning = fixture.opening("morning")
    # The second recovery page crosses the boundary between the two original receipts.
    for start in (1, 121):
        morning.extend(fixture.read(f"early-{start}", "morning", start, start+119))
    partial_path = "src/partial.cpp"
    partial_lines = ["int verified_head;", "x" * 600 + "TRUNCATED_TAIL", "int never_read;"]
    partial_data = ("\n".join(partial_lines) + "\n").encode()
    fixture_path(fixture.workspace / partial_path).write_bytes(partial_data)
    morning.extend(fixture.record("partial", "morning", "ticket_read_file", {
        "path": partial_path, "start_line": 1, "line_count": 500}, {
        "ok": True, "path": partial_path, "version": digest(partial_data), "next_line": 3,
        "lines": [{"number": 1, "text": partial_lines[0], "truncated": False},
                  {"number": 2, "text": partial_lines[1][:600] + "…", "truncated": True}]}))
    with relay_process(script, root, backend) as endpoint:
        status, response, sent = fixture.send(endpoint, "morning", morning)
        assert status == 200, response
        assert all(line in str(sent["input"]) for line in fixture.lines[:240])

    turn = "recovered"
    fixture.job["outputLimitRecoveryTurn"] = "morning"
    policy = root / "budget/policy.json"
    data = json.loads(policy.read_bytes())
    data["agents"][fixture.actor]["pinnedContext"]["recovery_progress"] = {
        "session":fixture.actor, "thread":fixture.thread, "turn":"morning", "number":1,
        "notes":["Confirmed the ledger declarations. Check the tail."]}
    save(policy, data)
    fixture.dispatch(turn, resumed_from="morning")
    items = [{"type": "compaction", "encrypted_content": "old tool history"}, *fixture.opening(turn)]
    with relay_process(script, root, backend) as endpoint:
        def probe(label, reply):
            status, response, sent = fixture.send(endpoint, turn, items, reply)
            if sent:
                save(root / (label + ".json"), sent)
            assert status == 200, (label, status, response)
            selected, = response["output"]
            assert backend.counted[-1]["input"] == sent["input"]
            return sent, selected

        for start, end in ((1, 80), (81, 160), (220, 220)):
            args = {"next": "inspect", "reason": f"Obtain the exact declarations on lines {start} through {end}."}
            decision = tool_call(f"inspect-{start}", "ticket_checkpoint", args)
            read = tool_call(f"restored-{start}", "ticket_read_file",
                             {"path": fixture.path, "start_line": start, "line_count": end-start+1})
            def choose(sent):
                published = menu(sent)
                checkpoint = published.get("ticket_checkpoint", {})
                choices = checkpoint.get("parameters", {}).get("properties", {}).get("next", {}).get("enum", [])
                if "inspect" in choices:
                    return decision
                if "ticket_read_file" in published:
                    return read
                # Record what the old guard still allowed in the final request.
                return tool_call("no-more-inspection", "ticket_checkpoint",
                                 {"next": "report", "reason": "Report the verified declarations."})
            label = {1: "before-1", 81: "after-80", 220: "after-160"}[start]
            sent, selected = probe(label, choose)
            state = work_state(sent)
            assert state["resumed_from"] == "morning"
            assert state["output_limit_recovery"]["public_progress"] == ["Confirmed the ledger declarations. Check the tail."]
            assert all(marker not in str(sent) for marker in ("UNFINISHED-DELIVERY","OTHER-ACTOR"))
            assert "truncated tool arguments" in sent["instructions"]
            seen, = (source for source in state["reads"] if source["path"] == fixture.path)
            assert seen["path"] == fixture.path and seen["version"] == fixture.version
            assert seen["observed_ranges"] == [[1, 240]]
            if start == 1:
                retained = set()
                for excerpt in seen["exact_excerpts"]:
                    lo, hi = excerpt["start_line"], excerpt["end_line"]
                    assert excerpt["text"] == "\n".join(fixture.lines[lo-1:hi])
                    retained.update(range(lo, hi+1))
                visible = {n for n, line in enumerate(fixture.lines, 1) if line in str(sent["input"])}
                assert visible == retained and 0 < len(retained) < 48, retained
                assert all(any(n not in visible for n in range(lo, lo+80)) for lo in (1, 81))
                partial, = (source for source in state["reads"] if source["path"] == partial_path)
                assert partial["observed_ranges"] == [[1, 2]] and partial["version"] == digest(partial_data)
                assert visible_lines(sent, partial, "partial") == {1: partial_lines[0]}
                assert "TRUNCATED_TAIL" not in str(sent["input"]) and partial_lines[2] not in str(sent["input"])
            else:
                prior = 1 if start == 81 else 81
                visible = visible_lines(sent, seen, f"restored-{prior}")
                assert [visible.get(n) for n in range(prior, prior+80)] == fixture.lines[prior-1:prior+79]
            if selected == decision:
                items.extend(fixture.record(decision["call_id"], turn, decision["name"], args, {"ok": True, **args}))
                _, selected = probe(f"requested-{start}", read)
            assert selected == read, (label, sorted(menu(sent)), selected)
            items.extend(fixture.read(read["call_id"], turn, start, end))
        print("PASS: 1-240 observed before restart; sparse excerpts, two fresh 80-line receipts and inspection verified.")


def exercise_retry_tail(script, root, backend):
    f = RecoveredReadFixture(root, backend)
    f.lines = [f"entry_{n:02d}: " + "x" * 200 for n in range(1, 13)]
    data = ("\n".join(f.lines) + "\n").encode()
    fixture_path(f.workspace / f.path).write_bytes(data)
    f.version = digest(data)
    turn = "recovered"
    f.read("early-wide", "morning", 1, 12)
    f.dispatch(turn, resumed_from="morning")
    inspect = {"next": "inspect", "reason": "Recover the ledger declarations after restart."}
    f.record("focus", turn, "ticket_checkpoint", inspect, {"ok": True, **inspect})
    f.read("once-wide", turn, 1, 12)
    items = [{"type": "compaction", "encrypted_content": "native history"}, *f.opening(turn)]
    replies = []

    def choose(sent):
        save(root / f"attempt-{len(replies)+1}.json", sent)
        if not replies:
            args = {"path": f.path, "start_line": 1, "line_count": 12}
        else:
            source, = work_state(sent)["reads"]
            assert source["version"] == f.version and source["requested_range"] == [1, 12], source
            visible = visible_lines(sent, source, None)
            missing = set(range(1, 13)) - set(visible)
            assert missing == {n for a, b in source["missing_ranges"] for n in range(a, b+1)}, source
            assert 0 < len(visible) < len(f.lines) and all(visible[n] == f.lines[n-1] for n in visible)
            start, end = source["missing_ranges"][-1]
            assert 1 < start <= end == len(f.lines)
            args = {"path": f.path, "start_line": start, "line_count": end-start+1}
        replies.append(tool_call(f"read-{len(replies)+1}", "ticket_read_file", args))
        return replies[-1]

    with relay_process(script, root, backend) as endpoint:
        code, body, _ = f.send(endpoint, turn, items, reply=choose)
        assert code == 400 and len(replies)==1 and "output" not in body, (code,body,replies)
        # Non-native requests have no correction grant. Explicitly ask for the missing range.
        code, body, _ = f.send(endpoint, turn, items, reply=choose)
        save(root / "result.json", {"status": code, "responses": replies, "returned": body})
        assert len(replies) == 2 and code == 200 and body.get("output") == [replies[1]], (code, body, replies)
        tail = json.loads(replies[1]["arguments"])
        start, end = tail["start_line"], tail["start_line"] + tail["line_count"] - 1
        items.extend(f.read(replies[1]["call_id"], turn, start, end))
        message = {"type": "message", "role": "assistant", "content": [{"type": "output_text", "text": "Tail checked."}]}
        code, body, sent = f.send(endpoint, turn, items, reply=message)
        assert code == 200 and body["output"] == [message], body
        source, = work_state(sent)["reads"]
        visible = visible_lines(sent, source, replies[1]["call_id"])
        assert all(visible.get(n) == f.lines[n-1] for n in range(start, end+1))
        save(root / "tail-material.json", sent)
        print(f"PASS: corrected repeat selected lines {start}-{end} from the missing ranges and received exact text.")


if __name__ == "__main__":
    script, scratch = (Path(arg).resolve() for arg in sys.argv[1:])
    scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="recovery-", dir=scratch))
    print("Recovered read evidence:", root, flush=True)
    with RecoveryBackend(("127.0.0.1", 0), Backend) as backend:
        backend.forwarded, backend.counted = [], []
        thread = threading.Thread(target=backend.serve_forever)
        thread.start()
        try:
            exercise_progress(script, root / "progress", backend)
            exercise_prior_replays(script, root / "prior-replays", backend)
            exercise_resume_prefix(script, root / "stable-prefix", backend)
            exercise_recovery_decision(script, root / "recovery-decision", backend)
            exercise_mixed_resume(script, root / "mixed-resume", backend)
            exercise(script, root / "main", backend)
            exercise_retry_tail(script, root / "retry-tail", backend)
            from RecoveredReadBoundaryTests import exercise as check_boundaries
            check_boundaries(script, root / "boundaries", backend)
        finally:
            backend.shutdown()
            thread.join()
