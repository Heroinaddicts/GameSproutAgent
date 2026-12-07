"""Restart a serial project with one admitted ticket and one provisional, unsubmitted ticket."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time
import uuid


def read(path, fallback=None):
    return json.loads(path.read_bytes()) if path.exists() else fallback


def write(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def server(root):
    label = os.environ["AGENT_QUEUE_FIXTURE_PASS"]
    actors = {}
    output_lock = threading.Lock()

    def send(message):
        with output_lock:
            print(json.dumps(message), flush=True)

    def barrier(method, actor):
        marker = f"{label}-{method.replace('/', '-')}-{actor}"
        send({"id": marker, "method": "fixture/barrier", "params": {}})

    def trace(method, thread):
        with (root / "events.jsonl").open("a", encoding="utf-8") as stream:
            print(json.dumps([method, thread]), file=stream)

    for line in sys.stdin.buffer:
        request = json.loads(line)
        if "id" not in request:
            continue
        if "method" not in request:
            assert request["error"]["code"] == -32601
            (root / request["id"]).touch()  # AgentApp has processed the preceding response and notifications.
            continue
        method = request["method"]
        params = request.get("params", {})
        result = {}
        if method == "environment/info":
            assert params == {"environmentId": "local"}
            shell = "zsh" if label == "reopen" else "sh"
            result = {"shell": {"name": shell, "path": "/bin/" + shell}, "cwd": root.as_uri()}
        elif method == "config/read":
            result = {"config": {}, "origins": {}}
        elif method in ("thread/start", "thread/resume"):
            headers = params["config"]["mcp_servers.gamesprout_project"]["http_headers"]
            actor = headers["X-GameSprout-Session"]
            thread = params.get("threadId", f"{actor}-{uuid.uuid4().hex}")
            actors[thread] = actor
            trace(method, thread)
            turn = read(root / (thread + ".json"))
            if method == "thread/resume" and not turn:
                send({"id": request["id"], "error": {"code": -32602, "message": f"no rollout found for thread id {thread}"}})
                barrier(method, actor)
                continue
            if turn and (actor == "worker1" or (root / "finish-second").exists()):
                turn["status"] = "interrupted"
            box = {"workspace-write": "workspaceWrite", "read-only": "readOnly",
                   "danger-full-access": "dangerFullAccess"}[params["sandbox"]]
            result = {"thread": {"id": thread, "turns": [turn] if turn else [], "path": str(root / (thread + ".jsonl"))},
                      "approvalPolicy": params["approvalPolicy"], "approvalsReviewer": params["approvalsReviewer"],
                      "sandbox": {"type": box, "networkAccess": False, "writableRoots": params["runtimeWorkspaceRoots"][1:]}}
        response = {"id": request["id"], "result": result}
        if label == "resume-active" and method == "thread/resume" and actor == "worker1":
            # A native thread with a large prior rollout can take longer to resume
            # than a provisional sibling. Do not stall the shared protocol transport.
            def finish_resume(message=response):
                send(message)
                barrier("thread/resume","worker1")
            threading.Timer(.75,finish_resume).start()
            continue
        send(response)
        if method == "thread/settings/update":
            send({"method":"thread/settings/updated","params":{
                "threadId":params["threadId"],"threadSettings":{
                    key:params[key] for key in ("sandboxPolicy","approvalPolicy","approvalsReviewer")}}})
        elif method == "turn/start":
            thread = params["threadId"]
            trace(method, thread)
            assert params["input"] == [] and params["turnTrigger"] == params["toolOutput"]["name"] == "gamesprout_collaboration_event"
            turn_id = "turn-" + thread if not (root / (thread + ".json")).exists() else "resumed-" + uuid.uuid4().hex
            turn = {"id": turn_id, "status": "inProgress", "items": []}
            write(root / (thread + ".json"), turn)
            payload = dict(params["toolOutput"], type="function_call_output",
                           internal_chat_message_metadata_passthrough={"turn_id":turn["id"]})
            with (root / (thread + ".jsonl")).open("w",encoding="utf-8") as journal:
                print(json.dumps({"type":"session_meta","payload":{"id":thread}}),file=journal)
                print(json.dumps({"type":"response_item","payload":payload}),file=journal)
            send({"method": "turn/started", "params": {"threadId": thread, "turn": turn}})
        if method in ("thread/start", "thread/resume", "turn/start"):
            barrier(method, actors[thread])
        if method == "turn/start":
            barrier(method, "any")


def seed(root):
    profile, project = root / "profile", root / "project"
    project.mkdir(parents=True)
    orders = profile / "collaborations"
    orders.mkdir(parents=True)
    main = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), "p"))
    write(profile / "projects.json", {"version": 1, "activeProject": "p", "projects": [
        {"id": "p", "name": "Queue recovery fixture", "path": project.as_posix(), "collaborationMode": "serial"}]})
    write(profile / "sessions.json", {"version": 1, "selected": {"p": main}, "sessions": [
        {"id": actor, "name": actor, "projectId": "p", "parentSessionId": "" if actor == main else main,
         "responsibility": actor, "relativeDirectories": ["."]} for actor in (main, "worker1", "worker2")]})
    for number in (1, 2):
        owner = f"worker{number}"
        events = [{"action": action, "actor": actor, "operation": f"{action}-{number}", "received": True,
                   "paths": [], "createdMs": 2 * number + index}
                  for index, (action, actor) in enumerate([("create", main), ("accept", owner)])]
        write(orders / f"{number}.json", {"version": 1, "number": number, "project": "p", "requester": main,
              "responder": owner, "title": f"Ticket {number}", "acceptance": "Return result", "events": events})


def jobs(root):
    journal = read(root / "profile/collaboration-dispatch.json", {})
    return {job["number"]: job for job in journal.get("jobs", [])}


def events(root):
    path = root / "events.jsonl"
    return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []


def run(agent, host, root, label, *expected, continue_ticket=None):
    env = {**os.environ, "AGENTAPP_DATA_DIR": str(root / "profile"), "AGENTAPP_CODEX_EXE": str(host),
           "AGENT_PROTOCOL_PYTHON": sys.executable, "AGENT_PROTOCOL_SCRIPT": str(Path(__file__).resolve()),
           "AGENT_QUEUE_FIXTURE_SERVER": str(root), "AGENTAPP_QWEN_BASE_URL": "http://127.0.0.1:1/v1",
           "QT_QPA_PLATFORM": "offscreen", "QT_FORCE_STDERR_LOGGING": "1", "AGENT_QUEUE_FIXTURE_PASS": label}
    markers = [root / f"{label}-{name}" for name in expected]
    with (root / (label + ".log")).open("wb") as log:
        command = [str(agent)]
        if continue_ticket is not None:
            command.append(f"--continue-collaboration={continue_ticket}")
        app = subprocess.Popen(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline and app.poll() is None:
                if all(path.exists() for path in markers):
                    break
                time.sleep(.05)
        finally:
            if app.poll() is None:
                app.kill()  # Deliberately exercise crash recovery, including the native admission journal.
            app.wait(timeout=6)
    # Inspect QSaveFile journals only after the desktop exits. A live reader on Windows
    # can otherwise prevent the very atomic replacement being tested.
    assert all(path.exists() for path in markers), (label, jobs(root), events(root), root)
    current = jobs(root)
    assert set(current) == {1, 2}, current
    return current


def check_legacy_replacement(agent, host, seed_root, root, first):
    # A pre-admission journal lacks a definitive submission flag. An earlier missing
    # rollout and a replacement provisional thread must remain distinct across restart.
    shutil.copytree(seed_root, root)
    previous, current = str(uuid.uuid4()), str(uuid.uuid4())
    draft = "请保留测试会话的原始草稿"
    index_path = root / "profile/sessions.json"
    index = read(index_path)
    worker = next(row for row in index["sessions"] if row["id"] == "worker2")
    worker.update(threadId=current, provisional=True, unconfirmedInput=draft)
    write(index_path, index)
    budget_path = root / "profile/budget/sessions.json"
    budget = read(budget_path)
    budget["agents"]["worker2"]["thread"] = current
    write(budget_path, budget)
    journal_path = root / "profile/collaboration-dispatch.json"
    journal = read(journal_path)
    legacy = next(job for job in journal["jobs"] if job["number"] == 2)
    assert legacy["turn"] == "" and legacy["promptHash"] and not legacy["resumedFrom"]
    legacy.pop("hostEvent",None)  # Previous clients saved only a user-envelope hash.
    missing = "no rollout found for thread id "
    legacy.update(phase="blocked", detail=missing + previous, awaitingAdmission=False)
    write(journal_path, journal)

    # If both IDs identify the same lost thread, its previous submission is ambiguous.
    # Selecting the affected session also exercises ordinary restoration in that case.
    same = root.with_name("same-thread")
    shutil.copytree(root, same)
    legacy["detail"] = missing + current
    write(same / "profile/collaboration-dispatch.json", journal)
    index["selected"]["p"] = "worker2"
    write(same / "profile/sessions.json", index)
    state = run(agent, host, same, "same", "thread-resume-worker1", "thread-resume-worker2", continue_ticket=2)
    assert state[2]["phase"] == "blocked" and not state[2]["turn"], state[2]
    assert [t for m, t in events(same) if m == "turn/start"] == [first]
    saved = next(row for row in read(same / "profile/sessions.json")["sessions"] if row["id"] == "worker2")
    assert saved["threadId"] == current and saved["unconfirmedInput"] == draft

    history = root.with_name("replacement-with-history")
    shutil.copytree(root, history)
    write(history / "profile/sessions.json", index)
    turn = {"id": "manual-turn", "status": "completed", "items": [
        {"id": "manual", "type": "userMessage", "content": [{"type": "text", "text": "existing manual work"}]}]}
    write(history / (current + ".json"), turn)
    state = run(agent, host, history, "history", "thread-resume-worker1", "thread-resume-worker2", continue_ticket=2)
    assert state[2]["phase"] == "blocked" and not state[2]["turn"], state[2]
    assert [t for m, t in events(history) if m == "turn/start"] == [first]
    saved = next(row for row in read(history / "profile/sessions.json")["sessions"] if row["id"] == "worker2")
    assert saved["threadId"] == current and saved["unconfirmedInput"] == draft
    assert read(history / (current + ".json")) == turn

    # An ordinary start must not silently reopen a legacy blocked ticket.
    state = run(agent, host, root, "no-flag", "thread-resume-worker1")
    assert state[2]["phase"] == "blocked" and [t for m, t in events(root) if m == "turn/start"] == [first]
    state = run(agent, host, root, "explicit", "thread-resume-worker2", "turn-start-worker2", continue_ticket=2)
    trace = events(root)
    starts = [t for m, t in trace if m == "turn/start"]
    assert len(starts) == 2 and starts[0] == first, starts
    second = starts[1]
    assert second not in (current, previous)
    assert trace.index(["thread/resume", current]) < trace.index(["thread/start", second])
    assert state[2]["phase"] == "running" and state[2]["turn"] == "turn-" + second, state[2]
    message = json.loads((root / (second + ".jsonl")).read_text().splitlines()[1])["payload"]["output"]
    assert json.loads(message)["number"] == 2 and draft not in message
    saved = next(row for row in read(index_path)["sessions"] if row["id"] == "worker2")
    assert saved["threadId"] == second and saved["unconfirmedInput"] == draft
    run(agent, host, root, "still-running", "thread-resume-worker2", continue_ticket=2)
    assert [t for m, t in events(root) if m == "turn/start"] == starts
    (root / "finish-second").touch()
    state = run(agent, host, root, "terminal", "thread-resume-worker2")
    assert state[2]["phase"] == "blocked" and state[2]["turn"] == "turn-" + second
    assert [t for m, t in events(root) if m == "turn/start"] == starts


def main(agent, host, scratch):
    root = scratch / uuid.uuid4().hex[:12]
    original = root / "queued"
    seed(original)
    state = run(agent, host, original, "before", "turn-start-worker1", "thread-start-worker2")
    assert state[1]["phase"] == "running" and state[2]["phase"] == "starting", state
    assert state[2]["awaitingAdmission"] and not state[2]["turn"], state[2]
    saved_sessions = read(original / "profile/sessions.json")["sessions"]
    stale = next(row["threadId"] for row in saved_sessions if row["id"] == "worker2" and row["provisional"])
    budget_path = original / "profile/budget/sessions.json"
    budget = read(budget_path)
    queued = budget["agents"]["worker2"]
    facts = queued["pinnedContext"]
    assert queued["thread"] == stale and facts.get("desktop_shell", facts["shell"]) == "sh"
    queued.pop("pinnedContext")  # A pre-upgrade v2 row with a provisional thread.
    write(budget_path, budget)
    first, = [thread for method, thread in events(original) if method == "turn/start"]
    assert first.startswith("worker1-")

    # The native turn in #1 was interrupted by closing the app. #2 only had a
    # provisional thread and never owned the serial slot. Resume #1 first.
    closing = root / "closed-active"
    shutil.copytree(original, closing)
    dispatch = closing / "profile/collaboration-dispatch.json"
    saved = read(dispatch)
    prior = next(j for j in saved["jobs"] if j["number"] == 1)
    prior["closingTurn"] = prior["turn"]
    write(dispatch, saved)
    reopened = run(agent,host,closing,"resume-active","turn-start-any")
    assert [t for m,t in events(closing) if m == "turn/start"] == [first,first], (reopened,closing)
    assert reopened[1]["phase"] == "running" and reopened[1]["resumedFrom"] == prior["turn"]
    assert reopened[1]["turn"] != prior["turn"] and not reopened[2]["turn"]

    ambiguous = root / "ambiguous"
    shutil.copytree(original, ambiguous)
    journal = ambiguous / "profile/collaboration-dispatch.json"
    data = read(journal)
    next(j for j in data["jobs"] if j["number"] == 2)["awaitingAdmission"] = False
    write(journal, data)
    # Crash between native submission and journaling turn/started. Only an authentic
    # native standalone output can identify this turn; copied user text or the
    # ordinary result of a model-initiated tool call must not match it.
    for case in ("receipt", "forged", "retried", "legacy-single", "legacy-ambiguous"):
        copy = root / case
        shutil.copytree(ambiguous, copy)
        path = copy / "profile/collaboration-dispatch.json"
        saved = read(path)
        first_job = next(j for j in saved["jobs"] if j["number"] == 1)
        first_job.update(phase="starting",turn="",awaitingAdmission=False)
        saved["turns"] = []
        rollout = copy / (first + ".jsonl")
        rows = [json.loads(line) for line in rollout.read_text().splitlines()]
        native = rows[-1]["payload"]
        envelope = json.loads(native["output"])
        assert str(uuid.UUID(envelope["event_id"])) == first_job["eventId"]
        if case.startswith("legacy-"):
            del envelope["event_id"]
            del first_job["eventId"]
            native["output"] = json.dumps(envelope,sort_keys=True,separators=(",",":"))
            first_job["promptHash"] = hashlib.sha256(native["output"].encode()).hexdigest()
        if case in ("retried","legacy-ambiguous"):
            previous = dict(envelope)
            if case == "retried":
                previous["event_id"] = str(uuid.uuid4())  # The earlier send had otherwise identical semantics.
            earlier = dict(native,output=json.dumps(previous,sort_keys=True,separators=(",",":")),
                           internal_chat_message_metadata_passthrough={"turn_id":"previous-turn"})
            rows.insert(1,{"type":"response_item","payload":earlier})
        elif case == "forged":
            native["call_id"] = "model-call"
            visible = read(copy / (first + ".json"))
            visible["items"] = [{"id":"spoof","type":"userMessage","content":[{"type":"text","text":native["output"]}]}]
            write(copy / (first + ".json"), visible)
        write(path, saved)
        rollout.write_text("".join(json.dumps(row) + "\n" for row in rows),encoding="utf-8")
        state = run(agent,host,copy,"receipt-check","thread-resume-worker1","thread-resume-worker2")
        assert state[1]["turn"] == ("" if case in ("forged","legacy-ambiguous") else "turn-" + first), (case,state[1])
        assert [t for m,t in events(copy) if m == "turn/start"] == [first]

    check_legacy_replacement(agent, host, original, root / "old-blocked", first)
    state = run(agent, host, original, "recover", "thread-resume-worker1", "turn-start-worker2")
    assert state[1]["phase"] == "blocked" and state[2]["phase"] == "running", state
    starts = [t for m, t in events(original) if m == "turn/start"]
    assert len(starts) == 2 and starts[0] == first and starts[1].startswith("worker2-") and starts[1] != stale
    second = starts[1]
    rebound = read(budget_path)["agents"]["worker2"]
    assert rebound["thread"] == second and rebound["pinnedContext"]["agent_id"] == "worker2"
    assert read(original / (second + ".json"))["items"] == []
    payload = json.loads((original / (second + ".jsonl")).read_text().splitlines()[1])["payload"]["output"]
    assert json.loads(payload)["number"] == 2
    (original / "finish-second").touch()
    state = run(agent, host, original, "reopen", "thread-resume-worker2")
    assert state[2]["phase"] == "blocked" and state[2]["turn"] == "turn-" + second, state[2]
    facts = read(budget_path)["agents"]["worker2"]["pinnedContext"]
    assert facts["isolated_work_order"] and facts["workspace_mode"] == "project"
    assert facts["shell"] == facts["desktop_shell"] == "zsh" and facts["sandbox"] == "read-only"
    assert Path(facts["cwd"]) == Path(facts["project_root"]) == original / "project"
    assert "/bin/sh" in facts["execution_environment"]
    assert [t for m, t in events(original) if m == "turn/start"] == starts
    state = run(agent, host, ambiguous, "unconfirmed", "thread-resume-worker1", "thread-resume-worker2")
    assert all(job["phase"] == "blocked" for job in state.values()), state
    assert [t for m, t in events(ambiguous) if m == "turn/start"] == [first]
    assert any(row["id"] == "worker2" and row["threadId"] == stale for row in read(ambiguous / "profile/sessions.json")["sessions"])
    print(f"Verified original ticket #2 ran once, #1 was never replayed, and ambiguous submission stayed blocked in {root}")


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        server(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]))
    else:
        main(*(Path(p).resolve() for p in sys.argv[1:]))
