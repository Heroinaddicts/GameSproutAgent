"""Restart a serial project with one admitted ticket and one provisional, unsubmitted ticket."""
import errno
import hashlib
import json
import os
import re
import tempfile
from pathlib import Path
from TestModelFixture import offline_profile
import shutil
import subprocess
import sys
import threading
import time
import uuid
from NativeHistoryFixture import NativeHistory, PAGES, UnavailableHistory, external_item
from NativeToolsFixture import local_shell


CWD_CASES = ("wrong-cwd", "empty-cwd", "missing-cwd")


def read(path, fallback=None):
    return json.loads(path.read_bytes()) if path.exists() else fallback


def write(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def server(root, read_thread=None, interleave=None):
    def report(exc):
        # Keep assertion values and native input out of the driver's diagnostics.
        if not isinstance(exc, Exception) or isinstance(exc, (BrokenPipeError, ConnectionResetError)):
            return
        marker = root / (os.environ["AGENT_QUEUE_FIXTURE_PASS"] + ".fixture-error.json")
        if marker.exists():
            return
        frame = exc.__traceback__
        while frame.tb_next:
            frame = frame.tb_next
        temporary = marker.with_suffix(f".{os.getpid()}.{threading.get_ident()}.tmp")
        write(temporary, dict(type=type(exc).__name__, function=frame.tb_frame.f_code.co_name, line=frame.tb_lineno))
        temporary.replace(marker)

    previous = threading.excepthook
    try:
        threading.excepthook = lambda args: report(args.exc_value)
        _serve(root, read_thread, interleave)
    except Exception as exc:
        report(exc)
        raise
    finally:
        threading.excepthook = previous


def _serve(root, read_thread, interleave):
    from NativeQueueFixture import NativeQueue, UnavailableQueue
    history = NativeHistory(root)
    label = os.environ["AGENT_QUEUE_FIXTURE_PASS"]
    disconnect = label in ("disconnect-receipt", "disconnect-unconfirmed")
    actors = {}
    queue = NativeQueue(root, actors)
    resumed = set()
    effective = {}
    output_lock = threading.Lock()

    def send(message):
        with output_lock:
            try:
                print(json.dumps(message), flush=True)
            except OSError as exc:
                # Windows can report a closed standard pipe as EINVAL.
                if os.name == "nt" and (exc.errno == errno.EINVAL or getattr(exc, "winerror", None) in (109, 232, 233)):
                    raise SystemExit(0) from None
                raise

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
        if interleave:
            request = interleave(request, send)
            if request is None:
                continue
        if "method" not in request:
            assert request["error"]["code"] == -32601
            (root / request["id"]).touch()  # AgentApp has processed the preceding response and notifications.
            continue
        method = request["method"]
        params = request.get("params", {})
        result = {}
        if method.startswith("thread/queue/"):
            assert method in ("thread/queue/list","thread/queue/delete"), "Background work entered the user queue"
            thread = params["threadId"]
            try:
                result = queue.request(method,params,actors.get(thread))
            except UnavailableQueue as exc:
                trace(method, thread)
                send({"id": request["id"], "error": exc.error})
                if exc.actor:
                    barrier(method, exc.actor)
                continue
            send({"id": request["id"], "result": result})
            # Resume publishes the snapshot only after the native queue is reconciled.
            # A capability probe before resume does not confirm the snapshot.
            if thread in resumed:
                resumed.remove(thread)
                barrier("thread/resume", actors[thread])
            continue
        if method == "environment/info":
            assert params == {"environmentId": "local"}
            shell = "zsh" if label == "reopen" else "sh"
            result = {"shell": local_shell(shell, "/bin/" + shell), "cwd": root.as_uri()}
        elif method == "config/read":
            result = {"config": {}, "origins": {}}
        elif method in PAGES or method == "thread/read":
            thread = params["threadId"]
            if read_thread and (method == "thread/read" or thread not in history.turns):
                # A detached fixture can leave unrelated threads to the native store.
                reply = read_thread(method, params)
                if reply is not None:
                    trace(method, thread)
                    send({"id": request["id"], **reply})
                    continue
            # Detached probes can precede resume. Consult the fixture store, not the
            # per-connection resume cache, without inventing an empty history.
            if thread not in history.turns:
                turn = read(root / (thread + ".json"))
                if turn is not None:
                    history.turns[thread] = read(root / (thread + ".older.json"), []) + ([turn] if turn else [])
            with (root / "probes.jsonl").open("a", encoding="utf-8") as out:
                print(json.dumps([label, method, thread]), file=out)
            finished = False
            try:
                if method == "thread/read":
                    assert params["includeTurns"] is False
                    if thread not in history.turns and thread not in history.unmaterialized:
                        raise UnavailableHistory(method, thread)
                    turns = history.turns.get(thread)
                    active = turns and turns[-1]["status"] == "inProgress"
                    status = {"type":"active", "activeFlags":[]} if active else {"type":"idle"}
                    result = {"thread":{"id":thread, "turns":[], "status":status}}
                else:
                    result, finished = history.page(method, params, turn_limit=1 if label == "receipt-check" else 50)
            except UnavailableHistory as error:
                send({"id": request["id"], "error": error.error})
                continue
            send({"id": request["id"], "result": result})
            if finished and label == "resume-before-history":
                # The deliberately inconsistent active snapshot fails before queue reconciliation.
                barrier("thread/resume", actors[thread])
            continue
        elif method in ("thread/start", "thread/resume"):
            from NativeToolsFixture import actor_for, catalog
            actor = actor_for(root / "profile", params)
            if method == "thread/start":
                catalog(params)
            thread = params.get("threadId", f"{actor}-{uuid.uuid4().hex}")
            trace(method, thread)
            turn = read(root / (thread + ".json"))
            if method == "thread/start":
                history.unmaterialized.add(thread)
            if method == "thread/resume" and turn is None:
                send({"id": request["id"], "error": UnavailableHistory(method, thread).error})
                barrier(method, actor)
                continue
            actors[thread] = actor
            if turn and (actor == "worker1" or (root / "finish-second").exists()):
                turn["status"] = "interrupted"
            box = {"workspace-write": "workspaceWrite", "read-only": "readOnly",
                   "danger-full-access": "dangerFullAccess"}[params["sandbox"]]
            sandbox = {"type": box}
            if box != "dangerFullAccess":
                sandbox["networkAccess"] = False
            if box == "workspaceWrite":
                sandbox["writableRoots"] = params["runtimeWorkspaceRoots"][1:]
            status = {"type": "active", "activeFlags": []} if turn and turn["status"] == "inProgress" else {"type": "idle"}
            result = {"thread": {"id": thread, "turns": [turn] if turn else [], "status": status},
                      "cwd": params["cwd"], "approvalPolicy": params["approvalPolicy"],
                      "approvalsReviewer": params["approvalsReviewer"], "sandbox": sandbox}
            if label == "resume-before-history" and method == "thread/resume" and actor == "worker1":
                result["thread"].update(status={"type": "active", "activeFlags": []}, turns=[])
            if method == "thread/resume":
                older = read(root / (thread + ".older.json"), [])
                result["thread"]["turns"] = older + result["thread"]["turns"]
                history.resume(params, result["thread"])
                resumed.add(thread)
            effective[thread] = (result["approvalPolicy"], result["approvalsReviewer"], sandbox, result["cwd"])
            if label == "same-policy" and actor == "worker1":
                assert effective[thread][:3] == ("never", "user", {"type": "readOnly", "networkAccess": False})
                assert Path(result["cwd"]) == root / "project"
                write(root / "resumed-settings.json", {key: result[key] for key in ("cwd", "sandbox", "approvalPolicy", "approvalsReviewer")})
        response = {"id": request["id"], "result": result}
        if label == "resume-active" and method == "thread/resume" and actor == "worker1":
            # A native thread with a large prior rollout can take longer to resume
            # than a provisional sibling. Do not stall the shared protocol transport.
            def finish_resume(message=response):
                send(message)
            threading.Timer(.75,finish_resume).start()
            continue
        if disconnect and method == "thread/resume" and actor == "worker1":
            # The original server exited inside turn/start. Hold this new connection's
            # reply until the driver has observed the desktop reconnect and killed it.
            (root / f"{label}-reconnect-worker1").touch()
            continue
        if not (disconnect and method == "turn/start"):
            send(response)
        if method == "thread/settings/update":
            thread = params["threadId"]
            trace(method, thread)
            settings = {key: params[key] for key in ("approvalPolicy", "approvalsReviewer", "sandboxPolicy", "cwd")}
            if label in CWD_CASES and actors[thread] == "worker1":
                assert Path(settings["cwd"]) == root / "project", settings
                if label == "missing-cwd":
                    del settings["cwd"]
                else:
                    settings["cwd"] = "" if label == "empty-cwd" else root.as_posix()
            policy = (settings["approvalPolicy"], settings["approvalsReviewer"], settings["sandboxPolicy"], settings.get("cwd"))
            if policy == effective[thread]:
                continue  # Native Codex acknowledges unchanged settings without a change event.
            effective[thread] = policy
            notification = {"method": "thread/settings/updated", "params": {"threadId": thread, "threadSettings": settings}}
            send(notification)
            if label in CWD_CASES:
                case = label if actors[thread] == "worker1" else "valid-cwd"
                write(root / (case + "-notification.json"), {"requestedCwd": params["cwd"], "notification": notification})
        elif method == "turn/start":
            thread = params["threadId"]
            trace(method, thread)
            assert params["input"] == [] and params["turnTrigger"] == params["toolOutput"]["name"] == "gamesprout_collaboration_event"
            turn_id = "turn-" + thread if not (root / (thread + ".json")).exists() else "resumed-" + uuid.uuid4().hex
            turn = {"id": turn_id, "status": "inProgress", "items": []}
            if label != "disconnect-unconfirmed":
                turn["items"].append(external_item(params["toolOutput"], "external-" + turn_id))
            write(root / (thread + ".json"), turn)
            history.unmaterialized.discard(thread)
            history.turns.setdefault(thread, []).append(turn)
            if disconnect:
                assert actors[thread] == "worker1" and json.loads(params["toolOutput"]["output"])["number"] == 1
                return  # Close the transport before the RPC reply or turn/started reaches AgentApp.
            send({"method": "turn/started", "params": {"threadId": thread, "turn": turn}})
        if method in ("thread/start", "turn/start"):
            barrier(method, actors[thread])
        if method == "turn/start":
            barrier(method, "any")


def seed(root):
    profile, project = root / "profile", root / "project"
    (project/"qa-second").mkdir(parents=True)
    orders = profile / "collaborations"
    orders.mkdir(parents=True)
    main = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), "p"))
    write(profile / "projects.json", {"version": 1, "activeProject": "p", "executionMode": "serial", "projects": [
        {"id": "p", "name": "Queue recovery fixture", "path": project.as_posix()}]})
    write(profile / "sessions.json", {"version": 1, "selected": {"p": main}, "sessions": [
        {"id": actor, "name": actor, "projectId": "p", "parentSessionId": "" if actor == main else main,
         "responsibility": actor, "relativeDirectories": [".","qa-second"] if actor == "worker2" else ["."]} for actor in (main, "worker1", "worker2")]})
    for number in (1, 2):
        owner = f"worker{number}"
        events = [{"action": action, "actor": actor, "operation": f"{action}-{number}", "received": True,
                   "paths": [], "createdMs": 2 * number + index}
                  for index, (action, actor) in enumerate([("create", main), ("accept", owner)])]
        write(orders / f"{number}.json", {"version": 1, "number": number, "project": "p", "requester": main,
              "responder": owner, "title": f"Ticket {number}", "acceptance": "Return result", "events": events,
              "workflow":dict(mode="standard",stage="work",specRevision=0,verificationOnly=False)})


def jobs(root):
    journal = read(root / "profile/collaboration-dispatch.json", {})
    return {job["number"]: job for job in journal.get("jobs", [])}


def events(root):
    path = root / "events.jsonl"
    return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []


def probes(root, label, thread):
    path = root / "probes.jsonl"
    rows = path.read_bytes().splitlines() if path.exists() else []
    return [method for tag, method, key in map(json.loads, rows) if (tag, key) == (label, thread)]


def submitted_event(root, thread):
    turn = read(root / (thread + ".json"))
    entry, = turn["items"]
    assert entry == external_item(dict(name="gamesprout_collaboration_event", output=entry["output"]),
                                  "external-" + turn["id"]), entry
    return turn["id"], entry


STARTUP = re.compile(
    rb"AgentApp startup pid=(\d+) phase=(main|qapplication|foundation_create|foundation_initialize|"
    rb"foundation_launch|plugin_root|plugin_start|plugin_load|plugin_initialize|plugin_launch|"
    rb"plugin_discovery|plugin_before_initialize|plugin_launch_finished|plugin_stop|plugin_release|plugin_unload|"
    rb"window_create|window_destroy|workbench|event_loop|first_update|foundation_release|shutdown_handlers)"
    rb" event=(begin|end|failed) elapsed_ms=(\d+)(?: (module|exit_code)=(-?\d+))?")


def startup_trace(log, size, pid, path):
    # Keep only this process's typed startup fields. Qt diagnostics and native
    # server output can include local paths or request data.
    first_failed = last = None
    with path.open("wb") as safe:
        while size:
            line = log.readline(size)
            if not line.endswith(b"\n"):
                break
            size -= len(line)
            match = STARTUP.fullmatch(line.rstrip(b"\r\n"))
            if not match or int(match[1]) != pid:
                continue
            safe.write(line)
            last = dict(phase=match[2].decode(), event=match[3].decode(), elapsed_ms=int(match[4]))
            if match[5]:
                last[match[5].decode()] = int(match[6])
            if last["event"] == "failed" and first_failed is None:
                first_failed = last
    return first_failed, last


def drive(agent, host, root, label, *expected, continue_ticket=None, script=__file__, plugins=None):
    env = {**os.environ, "AGENTAPP_DATA_DIR": offline_profile(root / "profile"), "AGENTAPP_CODEX_EXE": str(host),
           "AGENTAPP_PYTHON": sys.executable, "AGENT_PROTOCOL_PYTHON": sys.executable, "AGENT_PROTOCOL_SCRIPT": str(Path(script).resolve()),
           "AGENT_QUEUE_FIXTURE_SERVER": str(root),
           "QT_QPA_PLATFORM": "offscreen", "QT_FORCE_STDERR_LOGGING": "1", "AGENT_QUEUE_FIXTURE_PASS": label}
    env["AGENTAPP_STARTUP_TRACE"] = "1"
    markers = {name: root / f"{label}-{name}" for name in expected}
    record = root / (label + ".startup.json")
    failure = root / (label + ".fixture-error.json")
    # Windows keeps inherited handles alive beyond AgentApp. Delete on last
    # close, outside the profile tree copied by the next crash-recovery case.
    # Establish independent reader/writer handles before spawn. In particular
    # Windows mmap can reset an inherited file pointer even for a read-only map.
    def writer(name, flags):
        return os.open(name, flags | getattr(os, "O_TEMPORARY", 0))

    with tempfile.NamedTemporaryFile(dir=root.parent) as reader, open(reader.name, "wb", opener=writer) as log:
        command = [str(agent)]
        if continue_ticket is not None:
            command.append(f"--continue-collaboration={continue_ticket}")
        if plugins:
            command.append(f"--plugin-dir={plugins}")
        start = time.monotonic()
        app = subprocess.Popen(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
        outcome = "driver_interrupted"
        try:
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline and app.poll() is None:
                if failure.exists():
                    outcome = "fixture_error"
                    break
                if all(path.exists() for path in markers.values()):
                    outcome = "markers"
                    break
                time.sleep(.05)
            else:
                outcome = "timeout"
        finally:
            code = app.poll()
            if code is not None:
                outcome = "crash" if code < 0 or code >= 0x80000000 else "early_exit"
            # Persist the live state before deliberately killing the application.
            # Read QSaveFile journals only after exit to avoid blocking replacement.
            evidence = dict(pid=app.pid, elapsed_ms=int((time.monotonic() - start) * 1000),
                            outcome=outcome, driver_killed=code is None, exit_code=code,
                            missing=[name for name, marker in markers.items() if not marker.exists()])
            if failure.exists():
                evidence.update(outcome="fixture_error", fixture_error=read(failure))
            cutoff = os.fstat(log.fileno()).st_size
            try:
                write(record, evidence)
            finally:
                if code is None:
                    app.kill()
                evidence["returncode"] = app.wait(timeout=6)
                evidence["first_failed"], evidence["last_stage"] = startup_trace(reader, cutoff, app.pid, root / (label + ".log"))
                write(record, evidence)
    assert evidence["outcome"] == "markers" and not evidence["missing"], (label, evidence)


def run(agent, host, root, label, *expected, continue_ticket=None):
    drive(agent, host, root, label, *expected, continue_ticket=continue_ticket)
    current = jobs(root)
    assert set(current) == {1, 2}, current
    return current


def check_submitted_disconnect(agent, host, root):
    for label in ("disconnect-receipt", "disconnect-unconfirmed"):
        case = root / label
        seed(case)
        before = run(agent, host, case, label, "reconnect-worker1")
        trace = events(case)
        thread, = [t for method, t in trace if method == "turn/start"]
        assert thread.startswith("worker1-") and ["thread/resume", thread] in trace, trace
        job = before[1]
        assert job["phase"] == "starting" and not job["awaitingAdmission"] and not job["turn"], job
        shutil.copyfile(case / "profile/collaboration-dispatch.json", case / "before-restart-dispatch.json")
        native_turn = read(case / (thread + ".json"))["id"]
        receipt = label == "disconnect-receipt"
        if not receipt:
            # Resume is another source of snapshots. An active thread may predate its first rollout entry.
            pending = root / "resume-before-history"
            shutil.copytree(case, pending)
            journal = pending / "profile/project-execution.json"
            previous, = read(journal)["submitted"]
            assert previous["thread"] == thread and not previous["turn"], previous
            run(agent, host, pending, "resume-before-history", "thread-resume-worker1")
            assert read(journal)["submitted"] == [previous], read(journal)
            assert [t for m, t in events(pending) if m == "turn/start"] == [thread], events(pending)
        after = run(agent, host, case, "restart", "thread-resume-worker1", "turn-start-worker2")
        restarted = events(case)[len(trace):]
        assert ["thread/resume", thread] in restarted, restarted
        second, = [t for method, t in restarted if method == "turn/start"]
        assert second.startswith("worker2-") and after[2]["turn"] == "turn-" + second, after[2]
        assert after[1]["phase"] == "blocked" and after[1]["turn"] == (native_turn if receipt else ""), after[1]
        assert after[1]["eventId"] == job["eventId"] and not after[1]["resumedFrom"], after[1]


def check_blocked_replacement(agent, host, seed_root, root, first):
    # A missing thread and a replacement provisional thread must remain distinct across restart.
    shutil.copytree(seed_root, root)
    previous, current = str(uuid.uuid4()), str(uuid.uuid4())
    draft = "请保留测试会话的原始草稿"
    index_path = root / "profile/sessions.json"
    index = read(index_path)
    worker = next(row for row in index["sessions"] if row["id"] == "worker2")
    drafts = [dict(id=str(uuid.uuid4()), threadId=current, submissionId="", text=draft, skills=[],skillSpans=[])]
    worker.update(threadId=current, provisional=True, drafts=drafts)
    write(index_path, index)
    budget_path = root / "profile/budget/sessions.json"
    budget = read(budget_path)
    budget["agents"]["worker2"]["thread"] = current
    write(budget_path, budget)
    journal_path = root / "profile/collaboration-dispatch.json"
    journal = read(journal_path)
    pending = next(job for job in journal["jobs"] if job["number"] == 2)
    assert pending["turn"] == "" and pending["promptHash"] and not pending["resumedFrom"]
    assert str(uuid.UUID(pending["eventId"])) == pending["eventId"]
    missing = "no rollout found for thread id "
    pending.update(phase="blocked", detail="Paused before admission", missingThreadId=previous, awaitingAdmission=True)
    write(journal_path, journal)

    # Neither the same nor a different ID in a diagnostic proves the old
    # submission was never sent. Select B so it also undergoes a real open.
    index["selected"]["p"] = "worker2"
    for label, reported in (("same", current), ("different", previous)):
        ambiguous = root.with_name(label + "-thread")
        shutil.copytree(root, ambiguous)
        pending.pop("missingThreadId", None)
        pending.update(detail=missing + reported, awaitingAdmission=False)
        write(ambiguous / "profile/collaboration-dispatch.json", journal)
        write(ambiguous / "profile/sessions.json", index)
        state = run(agent, host, ambiguous, label, "thread-resume-worker1", "thread-queue-list-worker2", continue_ticket=2)
        assert state[2]["phase"] == "blocked" and not state[2]["turn"], state[2]
        assert [t for m, t in events(ambiguous) if m == "turn/start"] == [first]
        saved = next(row for row in read(ambiguous / "profile/sessions.json")["sessions"] if row["id"] == "worker2")
        assert saved["threadId"] == current and saved["drafts"] == drafts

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
    assert saved["threadId"] == current and saved["drafts"] == drafts
    assert read(history / (current + ".json")) == turn

    # An ordinary start must not silently reopen a blocked ticket.
    state = run(agent, host, root, "no-flag", "thread-resume-worker1")
    assert state[2]["phase"] == "blocked" and [t for m, t in events(root) if m == "turn/start"] == [first]
    state = run(agent, host, root, "explicit", "thread-queue-list-worker2", "turn-start-worker2", continue_ticket=2)
    trace = events(root)
    starts = [t for m, t in trace if m == "turn/start"]
    assert len(starts) == 2 and starts[0] == first, starts
    second = starts[1]
    assert second not in (current, previous)
    assert trace.index(["thread/queue/list", current]) < trace.index(["thread/start", second])
    assert ["thread/resume", current] not in trace, "Missing thread bypassed manual queue verification"
    assert probes(root, "explicit", current) == ["thread/turns/list", "thread/read"]
    assert state[2]["phase"] == "running" and state[2]["turn"] == "turn-" + second, state[2]
    _, entry = submitted_event(root, second)
    message = entry["output"]
    assert json.loads(message)["number"] == 2 and draft not in message
    saved = next(row for row in read(index_path)["sessions"] if row["id"] == "worker2")
    assert saved["threadId"] == second and saved["drafts"] == drafts
    run(agent, host, root, "still-running", "thread-resume-worker2", continue_ticket=2)
    assert [t for m, t in events(root) if m == "turn/start"] == starts
    (root / "finish-second").touch()
    state = run(agent, host, root, "terminal", "thread-resume-worker2")
    assert state[2]["phase"] == "blocked" and state[2]["turn"] == "turn-" + second
    assert [t for m, t in events(root) if m == "turn/start"] == starts


def check_wrong_cwd(agent, host, root, case="wrong-cwd"):
    seed(root)
    # The second worker can start only after the first gives up the project's serial slot.
    state = run(agent, host, root, case, "turn-start-any")
    trace = events(root)
    first, = [thread for method, thread in trace if method == "thread/start" and thread.startswith("worker1-")]
    assert ["thread/settings/update", first] in trace, trace
    report = read(root / (case + "-notification.json"))
    assert Path(report["requestedCwd"]) == root / "project" and report["notification"]["params"]["threadId"] == first, report
    settings = report["notification"]["params"]["threadSettings"]
    if case == "missing-cwd":
        assert "cwd" not in settings, settings
    else:
        assert settings["cwd"] == ("" if case == "empty-cwd" else root.as_posix()), settings
    assert state[1]["phase"] == "blocked" and not state[1]["turn"], state[1]
    assert "未确认所选审批模式" in state[1]["detail"], state[1]
    second, = [thread for method, thread in trace if method == "turn/start"]
    assert second.startswith("worker2-") and state[2]["phase"] == "running" and state[2]["turn"] == "turn-" + second, state[2]
    valid = read(root / "valid-cwd-notification.json")
    params = valid["notification"]["params"]
    assert params["threadId"] == second and Path(valid["requestedCwd"]) == Path(params["threadSettings"]["cwd"]) == root / "project", valid


def check_approval_cwds(agent, host, scratch):
    root = scratch / uuid.uuid4().hex[:12]
    for case in CWD_CASES:
        check_wrong_cwd(agent, host, root / case, case)
        print(f"Verified {case} blocks ticket #1 and a matching cwd starts ticket #2 in {root / case}", flush=True)


def check_same_policy(agent, host, same_policy):
    seed(same_policy)
    order_path = same_policy / "profile/collaborations/2.json"
    second_order = read(order_path)
    second_order["responder"] = second_order["events"][1]["actor"] = "worker1"
    write(order_path, second_order)
    thread = str(uuid.uuid4())
    index_path = same_policy / "profile/sessions.json"
    index = read(index_path)
    next(s for s in index["sessions"] if s["id"]=="worker1")["threadId"] = thread
    write(index_path, index)
    write(same_policy / (thread+".json"),dict(id="stopped-turn",status="interrupted",items=[]))
    stopped = dict(number=1, revision=2, kind="execute", owner="worker1", phase="blocked",
                   title="Ticket 1", turn="stopped-turn", userStoppedTurn="stopped-turn")
    pending = dict(number=2, revision=2, kind="execute", owner="worker1", phase="blocked",
                   title="Ticket 2", turn="", awaitingAdmission=True)
    write(same_policy / "profile/collaboration-dispatch.json", dict(version=1, jobs=[stopped,pending], turns=[]))
    result = run(agent,host,same_policy,"same-policy","turn-start-worker1",continue_ticket=2)
    assert result[1]["turn"] == result[1]["userStoppedTurn"] == "stopped-turn" and result[1]["phase"] == "blocked"
    assert result[2]["phase"] == "running" and not result[2]["receiptOnly"]
    trace = events(same_policy)
    assert [t for method, t in trace if method == "turn/start"] == [thread], trace
    assert all(method != "thread/settings/update" for method, _ in trace), trace
    turn, payload = submitted_event(same_policy, thread)
    envelope = json.loads(payload["output"])
    assert (envelope["number"], envelope["revision"], envelope["kind"], envelope["responder"]) == (2, 2, "execute", "worker1"), envelope
    assert envelope["event_id"] == result[2]["eventId"]
    assert turn != "stopped-turn" and turn == result[2]["turn"]


def check_older_blocked_turn(agent, host, root):
    seed(root)
    profile = root / "profile"
    (profile / "collaborations/2.json").unlink()
    index = read(profile / "sessions.json")
    thread = str(uuid.uuid4())
    next(s for s in index["sessions"] if s["id"] == "worker1")["threadId"] = thread
    write(profile / "sessions.json", index)
    scope = dict(number=1,revision=2,owner="worker1",kind="execute",turn="original-blocked")
    write(profile / "collaboration-dispatch.json",dict(version=1,
          jobs=[dict(scope,phase="blocked",title="Ticket 1")],turns=[dict(scope,unfinished=False)]))
    # Only this old terminal receipt authorizes an explicit continuation.
    turns = [dict(id=scope["turn"],status="interrupted",items=[])]
    turns.extend(dict(id=f"recent-{i}",status="completed",items=[]) for i in range(50))
    write(root / (thread+".older.json"),turns[:-1])
    write(root / (thread+".json"),turns[-1])
    drive(agent,host,root,"older-blocked","turn-start-worker1",continue_ticket=1)
    trace = events(root)
    assert [t for m,t in trace if m=="turn/start"] == [thread], trace
    pages = [json.loads(row) for row in (root / "page-requests.jsonl").read_bytes().splitlines()]
    assert [p["offset"] for p in pages if p["method"]=="thread/turns/list"] == [0,50], pages
    assert all(p["turn"] != scope["turn"] for p in pages), "Reconciliation loaded earlier tool bodies"
    current = jobs(root)[1]
    assert current["phase"]=="running" and current["resumedFrom"]==scope["turn"], current
    assert current["turn"] == read(root / (thread+".json"))["id"] != scope["turn"], current


def check_workspace_preflight(agent, host, root):
    seed(root)
    # An invalid identity for #1 must not consume a model turn or starve #2.
    ticket = root / "profile/workspaces" / hashlib.sha256(b"p").hexdigest() / "tickets/1"
    ticket.mkdir(parents=True)
    write(ticket / "identity.json", {"projectRoot": "unrelated"})
    state = run(agent, host, root, "bad-workspace", "turn-start-worker2")
    assert state[1]["phase"] == "blocked" and state[1]["awaitingAdmission"] and not state[1]["turn"], state
    assert "未请求模型" in state[1]["detail"], state
    assert [t for m, t in events(root) if m == "turn/start"] == [state[2]["turn"].removeprefix("turn-")]


def check_first_open(agent, host, scratch):
    root = scratch / uuid.uuid4().hex[:12]
    seed(root)
    profile = root / "profile"
    index = read(profile / "sessions.json")
    next(s for s in index["sessions"] if s["id"] == "worker1")["relativeDirectories"] = ["component"]
    write(profile / "sessions.json", index)
    ticket = profile / "collaborations/1.json"
    accepted = read(ticket)

    # No thread exists and even thread/start must be absent for the missing directory.
    state = run(agent, host, root, "absent", "turn-start-worker2")
    first = state[1]
    assert (first["phase"], first["revision"], first["owner"]) == ("blocked", 2, "worker1"), state
    assert first["awaitingAdmission"] and not first["turn"] and not first["eventId"], first
    assert not any(t.startswith("worker1-") for m, t in events(root)), events(root)
    other, = [t for m, t in events(root) if m == "turn/start"]
    assert other.startswith("worker2-")

    (root / "project/component").mkdir()
    (root / "finish-second").touch()
    state = run(agent, host, root, "fixed", "thread-resume-worker2")
    assert state[1] == first and state[2]["phase"] == "blocked", state
    assert not any(t.startswith("worker1-") for m, t in events(root)), events(root)
    paused = state[2]

    state = run(agent, host, root, "explicit", "turn-start-worker1", continue_ticket=1)
    current = state[1]
    assert state[2] == paused and current["phase"] == "running" and not current["awaitingAdmission"], state
    trace = events(root)
    previous, thread = [t for m, t in trace if m == "turn/start"]
    assert previous == other and thread.startswith("worker1-") and current["turn"] == "turn-" + thread
    assert trace.index(["thread/settings/update", thread]) < trace.index(["turn/start", thread])
    turn, payload = submitted_event(root, thread)
    assert current["turn"] == turn
    event = json.loads(payload["output"])
    assert (event["number"], event["revision"], event["kind"], event["responder"]) == (1, 2, "execute", "worker1")
    assert event["event_id"] == current["eventId"] and not event.get("resumed_from"), event
    binding = read(profile / "workspaces" / hashlib.sha256(b"p").hexdigest() / "tickets/1/identity.json")
    assert binding["actorId"] == "worker1" and binding["writableDirectories"] == ["component"], binding
    restored = run(agent, host, root, "verify", "thread-resume-worker1")
    assert restored[1]["turn"] == current["turn"] and restored[2] == paused, restored
    assert read(ticket) == accepted and [t for m, t in events(root) if m == "turn/start"] == [other, thread]
    print(f"Verified single explicit admission after repairing the first open in {root}")


def check_admission_crash(agent, host, scratch):
    root = scratch / uuid.uuid4().hex[:12]
    seed(root)
    state = run(agent, host, root, "before", "turn-start-worker1", "thread-start-worker2")
    assert state[1]["phase"] == "running" and state[2]["phase"] == "starting"
    assert state[2]["awaitingAdmission"] and not state[2]["turn"]
    profile = root / "profile"
    sessions = read(profile / "sessions.json")["sessions"]
    stale, = [s["threadId"] for s in sessions if s["id"] == "worker2" and s["provisional"]]
    assert not (root / (stale + ".json")).exists()
    first, = [t for m, t in events(root) if m == "turn/start"]

    # #1 has yielded the serial slot. Lose power between Submitting's atomic
    # execution journal commit for #2 and RecordProjectTurnSubmission.
    path = profile / "collaboration-dispatch.json"
    data = read(path)
    prior = next(j for j in data["jobs"] if j["number"] == 1)
    prior["phase"] = "blocked"
    write(path, data)
    journal = profile / "project-execution.json"
    entry, = read(journal)["submitted"]
    assert entry["thread"] == first and entry["turn"] == prior["turn"]
    entry.update(owner="worker2", actor="worker2", thread=stale, turn="")
    write(journal, {"version":1, "submitted":[entry]})
    shutil.copyfile(journal, root / "at-crash-execution.json")
    shutil.copyfile(path, root / "at-crash-dispatch.json")

    state = run(agent, host, root, "admission", "turn-start-worker2")
    assert state[1]["phase"] == "blocked" and state[1]["turn"] == prior["turn"]
    assert state[2]["phase"] == "running" and not state[2]["awaitingAdmission"]
    starts = [t for m, t in events(root) if m == "turn/start"]
    assert len(starts) == 2 and starts[0] == first and starts[1] != stale, starts
    second = starts[1]
    turn, item = submitted_event(root, second)
    event = json.loads(item["output"])
    assert event["number"] == 2 and event["event_id"] == state[2]["eventId"]
    current, = read(journal)["submitted"]
    assert current["actor"] == current["owner"] == "worker2" and current["thread"] == second
    assert current["turn"] == turn == state[2]["turn"]
    (root / "finish-second").touch()
    after = run(agent, host, root, "admission-reopen", "thread-resume-worker2")
    assert after[2]["phase"] == "blocked" and after[2]["turn"] == turn
    assert not read(journal)["submitted"]
    assert [t for m, t in events(root) if m == "turn/start"] == starts
    print(f"Verified admission crash recovery without replay in {root}")


def main(agent, host, scratch):
    root = scratch / uuid.uuid4().hex[:12]
    check_workspace_preflight(agent, host, root / "bad-workspace")
    check_same_policy(agent, host, root / "same-policy")
    check_older_blocked_turn(agent, host, root / "older-blocked")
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
    initial_shell = "powershell" if os.name=="nt" else "zsh" if sys.platform=="darwin" else "sh"
    assert queued["thread"] == stale and facts.get("desktop_shell", facts["shell"]) == initial_shell
    if sys.platform=="darwin":
        assert facts["host_kernel"]=="darwin" and facts["shell"]=="zsh",facts
        assert not facts.get("native_commands") and "execution_os" not in facts,facts
    queued.pop("pinnedContext")  # A pre-upgrade v2 row with a provisional thread.
    write(budget_path, budget)
    first, = [thread for method, thread in events(original) if method == "turn/start"]
    assert first.startswith("worker1-")
    initial = events(original)
    assert initial.index(["thread/settings/update",first]) < initial.index(["turn/start",first])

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
    for case in ("receipt", "forged", "retried", "duplicate", "other-event", "other-project"):
        copy = root / case
        shutil.copytree(ambiguous, copy)
        path = copy / "profile/collaboration-dispatch.json"
        saved = read(path)
        first_job = next(j for j in saved["jobs"] if j["number"] == 1)
        first_job.update(phase="starting",turn="",awaitingAdmission=False)
        saved["turns"] = []
        turn, native = submitted_event(copy, first)
        envelope = json.loads(native["output"])
        assert str(uuid.UUID(envelope["event_id"])) == first_job["eventId"]
        assert first_job["promptHash"] == hashlib.sha256(native["output"].encode()).hexdigest()
        if case in ("other-event", "other-project"):
            wrong = {"event_id":str(uuid.uuid4())} if case=="other-event" else {"project":"different-project"}
            native["output"] = json.dumps({**envelope,**wrong},sort_keys=True,separators=(",",":"))
        has_previous = case in ("retried","duplicate")
        active = dict(id=turn, status="inProgress", items=[])
        if has_previous:
            previous = dict(envelope)
            if case == "retried":
                previous["event_id"] = str(uuid.uuid4())  # The earlier send had otherwise identical semantics.
            earlier = dict(native,output=json.dumps(previous,sort_keys=True,separators=(",",":")))
            prior = dict(id="previous-turn",status="completed",items=[external_item(earlier, "earlier")])
            write(copy / (first + ".older.json"), [prior])
        elif case == "forged":
            active["items"].append({"id":"spoof","type":"userMessage","content":[{"type":"text","text":native["output"]}]})
        write(path, saved)
        # Only the protocol can reconstruct the submission. Split matching
        # and nonmatching outputs across both header and item page boundaries.
        visible = external_item(native, "active-receipt")
        if case == "forged":
            visible["callId"] = "model-call"
        active["items"] += [{"type":"agentMessage", "id":f"note-{i}", "text":str(i)} for i in range(2)]
        active["items"].append(visible)
        write(copy / (first + ".json"), active)
        state = run(agent,host,copy,"receipt-check","thread-resume-worker1","thread-queue-list-worker2")
        assert state[1]["turn"] == ("" if case in ("forged","duplicate","other-event","other-project") else "turn-" + first), (case,state[1])
        pages = [json.loads(row) for row in (copy / "page-requests.jsonl").read_bytes().splitlines()]
        # The item limit is two. With older headers the entire thread is
        # audited once, so both an earlier duplicate and the active receipt count.
        scope = None if has_previous else active["id"]
        items = [(r["turn"],r["offset"]) for r in pages if r["thread"] == first and r["method"] == "thread/items/list"]
        assert items == [(scope,0),(scope,2)], (case,pages)
        assert [t for m,t in events(copy) if m == "turn/start"] == [first]

    check_submitted_disconnect(agent, host, root)
    check_blocked_replacement(agent, host, original, root / "blocked-replacement", first)
    state = run(agent, host, original, "recover", "thread-resume-worker1", "turn-start-worker2")
    assert state[1]["phase"] == "blocked" and state[2]["phase"] == "running", state
    starts = [t for m, t in events(original) if m == "turn/start"]
    assert len(starts) == 2 and starts[0] == first and starts[1].startswith("worker2-") and starts[1] != stale
    second = starts[1]
    rebound = read(budget_path)["agents"]["worker2"]
    assert rebound["thread"] == second and rebound["pinnedContext"]["agent_id"] == "worker2"
    turn, entry = submitted_event(original, second)
    assert turn == "turn-" + second and json.loads(entry["output"])["number"] == 2
    (original / "finish-second").touch()
    if os.name == "nt" or sys.platform=="darwin":
        # The packaged shell cannot change names. Make stale persisted facts
        # observable before reopening, as the sh -> zsh switch does on Unix.
        snapshot = read(budget_path)
        snapshot["agents"]["worker2"]["pinnedContext"].update(shell="sh", desktop_shell="sh")
        write(budget_path, snapshot)
    state = run(agent, host, original, "reopen", "thread-resume-worker2")
    assert state[2]["phase"] == "blocked" and state[2]["turn"] == "turn-" + second, state[2]
    facts = read(budget_path)["agents"]["worker2"]["pinnedContext"]
    assert facts["isolated_work_order"] and facts["workspace_mode"] == "project"
    assert facts["shell"] == facts["desktop_shell"] == ("powershell" if os.name == "nt" else "zsh")
    assert facts["sandbox"] == "read-only" and not facts["native_commands"]
    assert Path(facts["cwd"]) == Path(facts["project_root"]) == original / "project"
    assert "/bin/sh" in facts["execution_environment"]
    if sys.platform=="darwin":
        assert facts["host_kernel"]=="darwin" and "Linux /bin/sh" in facts["execution_environment"]
    assert [t for m, t in events(original) if m == "turn/start"] == starts
    state = run(agent, host, ambiguous, "unconfirmed", "thread-resume-worker1", "thread-queue-list-worker2")
    assert all(job["phase"] == "blocked" for job in state.values()), state
    assert probes(ambiguous, "unconfirmed", stale) == ["thread/turns/list", "thread/read"]
    assert ["thread/resume", stale] not in events(ambiguous), "Missing thread bypassed manual queue verification"
    assert not read(ambiguous / "profile/project-execution.json")["submitted"]
    assert [t for m, t in events(ambiguous) if m == "turn/start"] == [first]
    assert any(row["id"] == "worker2" and row["threadId"] == stale for row in read(ambiguous / "profile/sessions.json")["sessions"])
    print(f"Verified original ticket #2 ran once, #1 was never replayed, and ambiguous submission stayed blocked in {root}")


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        server(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]))
    elif sys.argv[1:2] == ["--admission-crash"]:
        check_admission_crash(*(Path(p).resolve() for p in sys.argv[2:]))
    elif sys.argv[1:2] == ["--first-open"]:
        check_first_open(*(Path(p).resolve() for p in sys.argv[2:]))
    elif sys.argv[1:2] == ["--approval-cwd"]:
        check_approval_cwds(*(Path(p).resolve() for p in sys.argv[2:]))
    else:
        main(*(Path(p).resolve() for p in sys.argv[1:]))
