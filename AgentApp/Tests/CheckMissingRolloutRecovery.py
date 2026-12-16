"""Reconcile a detached submission in Q before starting an accepted ticket in P."""
import hashlib
import json
import os
from pathlib import Path
import sys
import uuid

from CheckQueuedDispatchRecovery import drive, events, jobs, read, seed, server, submitted_event, write


THREAD = "c204765c-8309-4f5b-8749-d25d71f56046"
TURN = "q-turn"
MISSING = f"no rollout found for thread id {THREAD}"

# History may be missing while a new thread is still alive in memory.
# Each entry is one native reply, and only the last may admit P.
CASES = {
    "missing": ("missing", "metadata-missing"),
    "memory-only": ("missing", "metadata-active", "terminal"),
    "uncertain": ("service-error", "wrong-code", "wrong-thread", "active", "active-empty", "terminal"),
    "known-turn": ("missing", "other-terminal", "terminal"),
    "persistent-child": ("missing", "other-terminal", "terminal"),
    "ephemeral": (),
    "ephemeral-submitting": (),
}


def seed_projects(root, case):
    seed(root)
    profile = root / "profile"
    (profile / "collaborations/2.json").unlink()
    q = root / "q"
    q.mkdir()
    projects = read(profile / "projects.json")
    projects["executionMode"] = "serial"
    projects["projects"].append({"id": "q", "name": "Detached submission", "path": q.as_posix()})
    write(profile / "projects.json", projects)
    sessions = read(profile / "sessions.json")
    main = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), "q"))
    sessions["selected"]["q"] = main
    sessions["sessions"].append({"id": main, "projectId": "q", "name": "Q", "parentSessionId": "",
                                 "responsibility": "Q", "relativeDirectories": ["."]})
    worker = next(s for s in sessions["sessions"] if s["id"] == "worker2")
    worker.update(projectId="q", relativeDirectories=["."], parentSessionId=main, threadId=THREAD)
    write(profile / "sessions.json", sessions)
    submitted = {"project": "q", "owner": "worker2", "actor": "worker2", "thread": THREAD,
                 "turn": TURN if case == "known-turn" else ""}
    if case.startswith("ephemeral") or case == "persistent-child":
        for folder in ("agent-tasks","agent-runs"):
            (profile / folder).mkdir(exist_ok=True)
        identity = ["worker2", THREAD, "parent-turn", "child-call"]
        actor = hashlib.sha256(json.dumps(identity, separators=(",",":")).encode()).hexdigest()
        submitted.update(actor=actor, thread="child-"+THREAD, ephemeral=case.startswith("ephemeral"),
                         turn="" if case.endswith("-submitting") else TURN)
        write(profile / "agent-tasks" / (actor+".json"),dict(version=1,id=actor,session="worker2",parentThread=THREAD,
              parentTurn=identity[2],call=identity[3],cwd=str(q),createdMs=1000,title="Review",goal="Inspect",
              scope=".",input="Read",acceptance="Report",kind="read",budgetTokens=8192,verificationOnly=False))
        write(profile / "agent-runs" / ("run-"+actor+".json"),dict(version=1,id="run-"+actor,task=actor,
              session="worker2",parentThread=THREAD,thread=submitted["thread"],turn=submitted["turn"],
              status="running",activity="Review",result="",receipt={},startedMs=1000,updatedMs=1100))
    write(profile / "project-execution.json", {"version": 1, "submitted": [submitted]})


def serve(root, case):
    history = iter(s for s in CASES.get(case, ()) if not s.startswith("metadata-"))

    status = None
    def read_thread(method, params):
        nonlocal status
        thread = params["threadId"]
        assert thread == ("child-"+THREAD if case == "persistent-child" else THREAD), params
        if method == "thread/turns/list":
            assert params["sortDirection"]=="desc" and params["itemsView"]=="notLoaded"
            step = next(history, "unexpected")
        else:
            assert method == "thread/read" and params["includeTurns"] is False
            if status:
                reply = {"result":{"thread":{"id":thread,"status":status,"turns":[]}}}
                status = None
                return reply
            step = "metadata-active" if case == "memory-only" else "metadata-missing"
        if step in ("active", "active-empty", "other-terminal", "terminal"):
            status = {"type":"idle"} if step in ("other-terminal","terminal") else {"type":"active","activeFlags":[]}
            turns = [] if step == "active-empty" else [{
                "id":"other" if step == "other-terminal" else TURN, "itemsView":"notLoaded",
                "status":"inProgress" if step == "active" else "completed","items":[]}]
            reply = {"result":{"data":turns,"nextCursor":None}}
        elif step == "metadata-active":
            reply = {"result":{"thread":{"id":thread,"status":{"type":"active","activeFlags":[]},"turns":[]}}}
        else:
            code, message = {
                "missing": (-32600, f"no rollout found for thread id {thread}"),
                "metadata-missing": (-32600, f"thread not loaded: {THREAD}"),
                "service-error": (-32603, "temporarily unavailable"),
                "wrong-code": (-32602, MISSING),
                "wrong-thread": (-32600, MISSING + "-other"),
                "unexpected": (-32603, "unexpected extra recovery poll"),
            }[step]
            reply = {"error": {"code": code, "message": message}}
        with (root / "reads.jsonl").open("a", encoding="utf-8") as trace:
            print(json.dumps({"step": step, "request": params, "reply": reply}), file=trace)
        return reply

    server(root, read_thread)


def check(agent, host, root, case):
    print(f"Detached recovery {case}: {root}", flush=True)
    seed_projects(root, case)
    drive(agent, host, root, case, "turn-start-worker1", script=__file__)
    trace = events(root)
    detached = "child-"+THREAD if case.startswith("ephemeral") or case=="persistent-child" else THREAD
    path = root / "reads.jsonl"
    steps = [json.loads(line)["step"] for line in path.read_text().splitlines()] if path.exists() else []
    assert tuple(steps) == CASES[case], (case, steps, trace)
    thread, = [t for method, t in trace if method == "turn/start"]
    assert thread.startswith("worker1-"), trace
    expected = []
    for step in steps:
        if not step.startswith("metadata-"):
            expected.append(["thread/turns/list", detached])
        if step in ("active","active-empty","other-terminal","terminal","metadata-active","metadata-missing"):
            expected.append(["thread/read", detached])
    assert [e for e in trace if e[0] in ("thread/read","thread/turns/list","turn/start")] == (
        expected + [["turn/start",thread]]), trace
    if case.startswith("ephemeral"):
        run, = (root/"profile/agent-runs").glob("*.json")
        ended = read(run)
        assert ended["status"]=="interrupted" and ended["thread"]==detached and not ended["receipt"], ended
        assert all(t!=detached for _,t in trace), trace
    job = jobs(root)[1]
    assert (job["phase"], job["owner"], job["turn"]) == ("running", "worker1", "turn-" + thread), job
    submitted_turn, payload = submitted_event(root, thread)
    assert submitted_turn == job["turn"], (submitted_turn, job)
    order = json.loads(payload["output"])
    assert (order["number"], order["responder"], order["event_id"]) == (1, "worker1", job["eventId"]), order
    journal = root / "profile/project-execution.json"
    admitted, = read(journal)["submitted"]
    assert (admitted["project"], admitted["owner"], admitted["actor"], admitted["thread"], admitted["turn"]) == (
        "p", "worker1", "worker1", thread, job["turn"]), admitted

    # The shared host returns the interrupted turn on resume. It must never be submitted again.
    drive(agent, host, root, "reopen", "thread-resume-worker1", script=__file__)
    restored = jobs(root)[1]
    assert (restored["phase"], restored["turn"]) == ("blocked", job["turn"]), restored
    assert read(journal)["submitted"] == [], read(journal)
    assert [t for method, t in events(root) if method == "turn/start"] == [thread], events(root)
    assert all(t != detached for method, t in events(root)[len(trace):]), events(root)
    if case.startswith("ephemeral"):
        assert read(run)==ended, "Ephemeral work changed after second restart"
    print(f"Verified {case}: {steps} before one start for P and none for Q", flush=True)


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        serve(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]), os.environ["AGENT_QUEUE_FIXTURE_PASS"])
    else:
        agent, host, scratch = (Path(p).resolve() for p in sys.argv[1:4])
        os.environ["AGENTAPP_PYTHON"] = sys.executable
        root = scratch / uuid.uuid4().hex[:12]
        for case in sys.argv[4:] or CASES:
            check(agent, host, root / case, case)
