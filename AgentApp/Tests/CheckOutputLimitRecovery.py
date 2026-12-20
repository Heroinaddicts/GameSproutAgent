"""Exercise bounded ticket recovery through AgentApp's native dispatch and Qt dynamic tools."""
import json
import re
import os
from pathlib import Path
from TestModelFixture import offline_profile
import subprocess
import sys
import time
import traceback
import uuid

from CheckQueuedDispatchRecovery import jobs, read, seed, write
from NativeToolsFixture import native_item


NATIVE_LIMIT = "Incomplete response returned, reason: max_output_tokens"
RELAY_ERROR = {"message": "本次模型回复达到单次输出上限（16384 tokens），已停止自动重试。可继续原工单。",
               "type": "invalid_request_error", "code": "max_output_tokens"}
UNRELATED = "Invalid request: max_output_tokens must be a positive integer"
PAYMENT = "unexpected status 402 Payment Required: Insufficient Balance (request_id: fixture), url: http://127.0.0.1:1/internal/v1/responses"
SERVICE = "unexpected status 503 Service Unavailable: fixture review unavailable"
TIMEOUT = "stream disconnected before completion: request timed out"
REPORT = "proof.txt contains the assigned verification message."
RELAY_LIMIT = ("unexpected status 400 Bad Request: " + json.dumps({"error": RELAY_ERROR}, ensure_ascii=False)
               + ", url: http://127.0.0.1/v1/responses")

def terminal(code, **changes):
    fields = dict(type="invalid_request_error", code=code, message="No further response.",
                  phase="response", delivery="response_complete", tools_released=False)
    fields.update(changes)
    return json.dumps({"error": fields})


# (ticket, kind, dynamic action before the model stops, native terminal error)
LIMIT = (1, "execute", None, terminal("max_output_tokens"))
EMPTY = (1, "execute", None, terminal("empty_output"))
DELIVER = (1, "execute", "deliver", "")
REVIEW_LIMIT = (1, "review", None, LIMIT[-1])
SIGN = (1, "review", "sign", "")
REVIEW_GUARDS = ("review-unknown", "review-stopped", "review-version", "review-completed")
REVIEW_CASES = ("review-503", "review-timeout", "review-dependency", *REVIEW_GUARDS)
INITIAL = {
    "native": (LIMIT, DELIVER, SIGN),
    "relay": (EMPTY, DELIVER, SIGN),
    "cold": (EMPTY,),
    "cold-missing": (EMPTY,),
    "prose": ((1, "execute", None, NATIVE_LIMIT),),
    "diagnostic": ((1, "execute", None, RELAY_LIMIT),),
    "released": ((1, "execute", None, terminal("max_output_tokens", tools_released=True)),),
    "already-delivered": ((1, "execute", "deliver", LIMIT[-1]), (1, "review", "sign", LIMIT[-1])),
    "twice": (LIMIT, LIMIT),
    "lost-terminal": (LIMIT, LIMIT),
    "closed-during-recovery": (LIMIT, (1, "execute", None, "")),
    "review-twice": (LIMIT, DELIVER, REVIEW_LIMIT, REVIEW_LIMIT),
    "other": ((1, "execute", None, UNRELATED),),
    "payment": ((1, "execute", None, PAYMENT),),
    "payment-review": (DELIVER, (1, "review", None, PAYMENT)),
}


def steps(case, phase):
    if phase == "initial":
        if case == "delivery-inputs":
            return DELIVER, SIGN
        if case == "review-dependency":
            return (1, "execute", "create", ""), (2, "execute", "deliver", ""), (2, "review", None, SERVICE)
        if case in REVIEW_CASES:
            return DELIVER, (1, "review", None, TIMEOUT if case in ("review-timeout", "review-unknown") else SERVICE)
        return INITIAL[case]
    if phase in ("reopen", "after-sign"):
        # This unrelated owner confirms startup dispatch ran in the same serial project.
        return [(2, "execute", None, "Fixture sentinel completed with a terminal failure")]
    if phase == "restore":
        assert case == "cold"
        return DELIVER, SIGN
    assert phase == "manual"
    if case == "review-dependency":
        return (2, "review", "sign", ""), DELIVER, SIGN
    return [SIGN] if case in ("review-twice", "payment-review", "review-503", "review-timeout") else [DELIVER, SIGN]


def exercise_turn(root, thread, params, send, tool_result, wait):
    """The execution-protocol host supplies the provider outcome, AgentApp owns all ticket transitions."""
    try:
        case = os.environ["AGENT_OUTPUT_LIMIT_CASE"]
        phase = os.environ["AGENT_OUTPUT_LIMIT_PHASE"]
        assert params["input"] == [] and params["turnTrigger"] == params["toolOutput"]["name"] == "gamesprout_collaboration_event"
        event = json.loads(params["toolOutput"]["output"])
        actor = json.loads(params["additionalContext"]["gamesprout_session"]["value"])["id"]
        turn = "turn-" + uuid.uuid4().hex
        started = {"id": turn, "status": "inProgress", "items": []}
        ordinal = sum(row["phase"] == phase for row in starts(root))
        trace = root / "starts.jsonl"
        with trace.open("a", encoding="utf-8") as output:
            print(json.dumps({"turn": turn, "thread": thread, "actor": actor, "phase": phase, **event}), file=output)
        send({"method": "turn/started", "params": {"threadId": thread, "turn": started}})
        # Wait for the host to bind the turn before issuing dynamic calls.
        send({"id": "ready-" + turn, "method": "fixture/barrier", "params": {}})
        wait("ready-" + turn)
        ticket = {"number": event["number"], "revision": event["revision"]}

        receipts = []

        def call(name, arguments, *, expect_error=False):
            identity = "call-" + uuid.uuid4().hex
            result = tool_result(thread, turn, identity, name, arguments, expect_error=expect_error)
            text = result if expect_error else json.dumps(result, ensure_ascii=False, separators=(",", ":"))
            receipts.append(native_item(identity, name, arguments, text, not expect_error))
            return result

        order = call("collaboration_inbox", {"number": ticket["number"]})
        assert (order["revision"], order["execution_kind"], order["execution_phase"]) == (
            ticket["revision"], event["kind"], "running"), order
        if case == "revalidation":
            number, kind, action, error = event["number"], "review", "sign", ""
            assert phase == "reviews-restart" and actor == event["requester"]
            assert number in (1,2,3,4) and not any(row["number"]==number for row in starts(root)[:-1])
        else:
            number, kind, action, error = steps(case, phase)[ordinal]
        assert (event["number"], event["kind"]) == (number, kind), event
        if case == "delivery-inputs":
            from CheckDeliveryInputs import check_turn
            check_turn(kind, actor, ticket, order, call)
        elif kind == "review":
            assert actor == event["requester"] and order["status"] == "delivered"
            retest = case=="revalidation" and number in (2,4)
            revision, version = (6,2) if retest else (3,1)
            assert (event["revision"], event["delivery_version"]) == (revision, version), event
            delivery = call("collaboration_inbox", {"number": ticket["number"], "delivery_version": version})
            expected = "Checked version contract" if case=="revalidation" else REPORT
            assert delivery["note"] == expected, delivery
            if case=="revalidation" and not retest:
                source = call("collaboration_inbox",dict(number=number,delivery_version=version,
                                                         path="Implementation/version.go"))
                assert "const Version = 2" in source["file"]["text"],source
            if action == "sign":
                sign = dict(ticket, action="sign")
                if case == "revalidation":
                    sign["note"] = ("Verified the version 2 retest against the implementation" if retest else
                                    "Checked Implementation/version.go and confirmed const Version = 2")
                receipt = call("collaboration_request", sign)
                assert receipt["revision"] == revision+1 and receipt["status"] == "signed", receipt
        else:
            assert actor == event["responder"] == f"worker{number}" and order["status"] == "accepted"
            assert ticket["revision"] == 2, event
            if action == "create":
                child = call("collaboration_request", {"action": "create", "peer": "worker2",
                                                       "title": "Check dependency", "acceptance": REPORT})
                assert child["number"] == 2 and not child["existing_ticket"], child
            elif action == "deliver":
                proof = call("ticket_read_file", {"path": "proof.txt"})
                assert proof["lines"][0]["text"] == "verified", proof
                receipt = call("collaboration_request", dict(ticket, action="deliver", note=REPORT))
                assert receipt["revision"] == 3 and receipt["status"] == "delivered", receipt
        result = dict(started, status="failed" if error else "completed")
        if error:
            result["error"] = {"message": error, "codexErrorInfo": "other"}
        recovery_interrupted = (case, phase, ordinal) == ("closed-during-recovery", "initial", 1)
        if recovery_interrupted:
            result["status"] = "interrupted"
        snapshot = root / (thread + ".json")
        # The live notification omits tool items. On restart only the actual
        # persisted calls, with their original IDs and results, can prove progress.
        write(snapshot, read(snapshot, []) + [dict(result, items=[] if case == "cold-missing" else receipts)])
        lost = phase == "initial" and (case in ("cold", "cold-missing") or (case == "lost-terminal" and ordinal == 1))
        if not lost and not recovery_interrupted:
            send({"method": "turn/completed", "params": {"threadId": thread, "turn": result}})
        # Wait until AgentApp consumes all preceding notifications before killing the desktop.
        send({"id": "done-" + turn, "method": "fixture/barrier", "params": {}})
    except Exception:
        (root / "fixture-error").write_text(traceback.format_exc(), encoding="utf-8")


def starts(root):
    trace = root / "starts.jsonl"
    return [json.loads(line) for line in trace.read_bytes().splitlines() if line] if trace.exists() else []


def run(agent, host, root, case, phase, *, timeout=20):
    env = {**os.environ, "AGENTAPP_DATA_DIR": offline_profile(root / "profile"), "AGENTAPP_CODEX_EXE": str(host),
           "AGENTAPP_PYTHON": sys.executable,
           "AGENT_PROTOCOL_DIR": str(root), "AGENT_PROTOCOL_PYTHON": sys.executable,
           "AGENT_PROTOCOL_SCRIPT": str(Path(__file__).with_name("ExecutionProtocolServer.py").resolve()),
           "AGENT_OUTPUT_LIMIT_CASE": case, "AGENT_OUTPUT_LIMIT_PHASE": phase, "QT_QPA_PLATFORM": "offscreen"}
    command = [str(agent)]
    if phase == "manual":
        command.append("--continue-collaboration=2" if case == "review-dependency" else "--continue-collaboration=1")
    elif phase == "reopen" and case in REVIEW_GUARDS:
        command.append("--continue-collaboration=1")
    elif phase == "after-sign":
        command.append("--continue-collaboration=1,2")
    print(f"{case}/{phase}: {root}", flush=True)
    before = len(starts(root))
    expected = [(number, kind) for number, kind, action, error in steps(case, phase)]
    ready = root / "server-ready"
    ready.unlink(missing_ok=True)
    with (root / (phase + ".log")).open("wb") as log:
        app = subprocess.Popen(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            # Loading Debug plugins on a cold Windows host can take longer than the entire dispatch.
            startup_deadline = time.monotonic() + 90
            while not ready.exists() and app.poll() is None and time.monotonic() < startup_deadline:
                time.sleep(.05)
            assert ready.exists(), f"Protocol host did not start; desktop exit={app.poll()}, see {log.name}"
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline and app.poll() is None:
                if (root / "fixture-error").exists():
                    raise AssertionError((root / "fixture-error").read_text(encoding="utf-8"))
                # Only read protocol-host files during execution. On Windows a reader can block Qt's atomic journal replacement.
                current = starts(root)[before:]
                observed = [(row["number"], row["kind"]) for row in current]
                assert observed == expected[:len(observed)], (expected, observed)
                if observed == expected and all((root / ("done-" + r["turn"])).exists() for r in current):
                    break
                time.sleep(.05)
            else:
                raise AssertionError(f"Expected {expected}, saw {starts(root)[before:]}; "
                                     f"desktop exit={app.poll()}, see {log.name}")
        finally:
            if app.poll() is None:
                app.kill()
            app.wait(timeout=6)
    return current


def verify_signed(root, number=1):
    order = read(root / f"profile/collaborations/{number}.json")
    main, worker = order["requester"], order["responder"]
    events = order["events"]
    assert [(e["action"], e["actor"]) for e in events] == [
        ("create", main), ("accept", worker), ("deliver", worker), ("sign", main)], events
    operations = [e["operation"] for e in events[2:]]
    assert len(set(operations)) == len(operations), events
    assert all(re.fullmatch(r"dynamic:[0-9a-f]{64}", key) for key in operations), events
    assert number not in jobs(root), jobs(root)


def check_review(agent, host, root, case):
    seed(root)
    (root / "project/proof.txt").write_text("verified", encoding="utf-8")
    profile = root / "profile"
    sentinel = profile / "collaborations/2.json"
    sentinel.rename(root / "sentinel.json")
    initial = run(agent, host, root, case, "initial")
    last = initial[-1]
    number = last["number"]
    job = jobs(root)[number]
    assert (job["kind"], job["phase"], job["revision"], job["deliveryVersion"]) == ("review", "blocked", 3, 1), job
    assert job["turn"] == last["turn"] and not job["outputLimitRecoveryTurn"] and not job["resumedFrom"], job
    assert steps(case, "initial")[-1][-1] in job["detail"], job
    path = profile / f"collaborations/{number}.json"
    delivered = read(path)
    assert [e["action"] for e in delivered["events"]] == ["create", "accept", "deliver"]
    if case == "review-dependency":
        assert number == 2 and delivered["parentNumber"] == 1 and delivered["parentRevision"] == 2
        assert jobs(root)[1]["phase"] == "waiting"
    else:
        if case in REVIEW_GUARDS:
            # Even an explicit request cannot rely on error prose or a stale journal.
            journal_path = profile / "collaboration-dispatch.json"
            journal = read(journal_path)
            review = next(j for j in journal["jobs"] if j["number"] == number)
            snapshot = root / (last["thread"] + ".json")
            turns = read(snapshot)
            assert turns[-1]["id"] == last["turn"]
            if case == "review-unknown":
                turns[-1]["id"] = "another-turn"
            elif case == "review-stopped":
                review["userStoppedTurn"] = last["turn"]
                turns[-1] = dict(id=last["turn"], status="interrupted", items=[])
            elif case == "review-completed":
                turns[-1] = dict(id=last["turn"], status="completed", items=[])
            elif case == "review-version":
                review["deliveryVersion"] += 1
            write(journal_path, journal)
            write(snapshot, turns)
        (root / "sentinel.json").rename(sentinel)
        run(agent, host, root, case, "reopen")
        restored = jobs(root)[number]
        assert restored["phase"] == "blocked" and restored["turn"] == last["turn"], restored
        assert read(path) == delivered and not restored["continuedTurns"], restored
        if case in REVIEW_GUARDS:
            return
    dispatch = profile / "collaboration-dispatch.json"
    before_retry = read(dispatch)
    manual = run(agent, host, root, case, "manual")
    resumed = manual[0]
    for key in ("thread", "actor", "requester", "responder", "number", "kind", "revision", "delivery_version"):
        assert resumed[key] == last[key], (key, resumed, last)
    assert resumed["resumed_from"] == last["turn"] and resumed["reconcile"] is True
    assert resumed["event_id"] != last["event_id"] and resumed["turn"] != last["turn"]
    assert sum(s["number"] == number and s["kind"] == "execute" for s in starts(root)) == 1
    verify_signed(root, number)
    if case == "review-503":
        # A crash can leave a stale dispatch journal behind a committed signature.
        # Explicitly request both tickets. Only the independent sentinel may run.
        signed = read(path)
        write(dispatch, before_retry)
        run(agent, host, root, case, "after-sign")
        assert read(path) == signed and sum(s["number"] == 1 for s in starts(root)) == 3
        verify_signed(root)
    if case == "review-dependency":
        assert manual[1]["dependencies"] == [{"number": 2, "status": "signed", "delivery_version": 1}]
        assert sum(s["number"] == 1 and s["kind"] == "execute" for s in manual) == 1
        verify_signed(root)


def check_case(agent, host, root, case):
    seed(root)
    (root / "project/proof.txt").write_text("verified", encoding="utf-8")
    sentinel = root / "profile/collaborations/2.json"
    sentinel.rename(root / "sentinel.json")
    initial = run(agent, host, root, case, "initial")
    if case in ("cold", "cold-missing"):
        job = jobs(root)[1]
        assert job["phase"] == "running" and job["turn"] == initial[0]["turn"] and not job["resumedFrom"]
        if case == "cold":
            initial.extend(run(agent, host, root, case, "restore"))
    assert len({row["event_id"] for row in initial}) == len({row["turn"] for row in initial}) == len(initial)
    previous = None
    for row in initial:
        if row["kind"] == "review":
            assert row["actor"] == initial[0]["requester"] and (row["revision"], row["delivery_version"]) == (3, 1)
        if previous and previous["kind"] == row["kind"]:
            assert row["thread"] == previous["thread"] and row["revision"] == previous["revision"]
            assert row["resumed_from"] == previous["turn"] and row["reconcile"] is True, row
        else:
            assert not row.get("resumed_from"), row
        previous = row
    if case in ("native", "relay", "already-delivered", "cold"):
        verify_signed(root)
        return
    job, last = jobs(root)[1], initial[-1]
    phase = "running" if case in ("lost-terminal", "closed-during-recovery", "cold-missing") else "blocked"
    assert (job["phase"], job["turn"], job["revision"]) == (phase, last["turn"], last["revision"]), job
    actions = [e["action"] for e in read(root / "profile/collaborations/1.json")["events"]]
    assert actions == (["create", "accept", "deliver"] if last["kind"] == "review" else ["create", "accept"])
    if case in ("other", "payment", "payment-review", "prose", "diagnostic", "released", "cold-missing"):
        assert not job.get("outputLimitRecoveryTurn") and not job["resumedFrom"], job
    else:
        assert job["outputLimitRecoveryTurn"] == job["resumedFrom"] == initial[-2]["turn"], job
    if case == "closed-during-recovery":
        # The native host observed the interrupt after the desktop journaled its closing turn.
        journal_path = root / "profile/collaboration-dispatch.json"
        journal = read(journal_path)
        next(item for item in journal["jobs"] if item["number"] == 1)["closingTurn"] = last["turn"]
        write(journal_path, journal)
    (root / "sentinel.json").rename(sentinel)
    run(agent, host, root, case, "reopen")
    restored = jobs(root)[1]
    assert restored["phase"] == "blocked" and restored["turn"] == last["turn"], restored
    assert restored.get("outputLimitRecoveryTurn") == job.get("outputLimitRecoveryTurn"), restored
    if case in ("twice", "review-twice", "payment", "payment-review"):
        manual = run(agent, host, root, case, "manual")[0]
        assert manual["resumed_from"] == last["turn"] and manual["thread"] == last["thread"]
        assert manual["revision"] == last["revision"] and manual["kind"] == last["kind"]
        verify_signed(root)


if __name__ == "__main__":
    agent, host, scratch = (Path(arg).resolve() for arg in sys.argv[1:4])
    root = scratch / uuid.uuid4().hex[:12]
    cases = REVIEW_CASES if sys.argv[4:] == ["--review-recovery"] else sys.argv[4:]
    for case in cases or (name for name in INITIAL if not name.startswith("payment")):
        (check_review if case in REVIEW_CASES else check_case)(agent, host, root / case, case)
    print(f"Verified work-order dispatch outcomes in {root}")
