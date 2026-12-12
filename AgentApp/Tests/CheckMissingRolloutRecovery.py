"""Reconcile a detached submission in Q before starting an accepted ticket in P."""
import json
import os
from pathlib import Path
import sys
import uuid

from CheckQueuedDispatchRecovery import drive, events, jobs, read, seed, server, write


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
    worker.update(projectId="q", parentSessionId=main, threadId=THREAD)
    write(profile / "sessions.json", sessions)
    submitted = {"project": "q", "owner": "worker2", "actor": "worker2", "thread": THREAD,
                 "turn": TURN if case == "known-turn" else ""}
    write(profile / "project-execution.json", {"version": 1, "submitted": [submitted]})


def serve(root, case):
    history = iter(s for s in CASES.get(case, ()) if not s.startswith("metadata-"))

    def read_thread(params):
        assert params["threadId"] == THREAD and isinstance(params["includeTurns"], bool), params
        if params["includeTurns"]:
            step = next(history, "missing" if case == "missing" else "unexpected")
        else:
            step = "metadata-active" if case == "memory-only" else "metadata-missing"
        if step in ("active", "active-empty", "metadata-active", "other-terminal", "terminal"):
            status = {"type": "idle"} if step in ("other-terminal", "terminal") else {"type": "active", "activeFlags": []}
            turns = [] if not params["includeTurns"] or step == "active-empty" else [{
                "id": "other" if step == "other-terminal" else TURN,
                "status": "inProgress" if step == "active" else "completed", "items": []}]
            reply = {"result": {"thread": {"id": THREAD, "status": status, "turns": turns}}}
        else:
            code, message = {
                "missing": (-32600, MISSING),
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
    assert ["thread/read", THREAD] in trace, (case, trace)
    steps = [json.loads(line)["step"] for line in (root / "reads.jsonl").read_text().splitlines()]
    assert tuple(steps) == CASES[case], (case, steps, trace)
    thread, = [t for method, t in trace if method == "turn/start"]
    assert thread.startswith("worker1-"), trace
    assert [e for e in trace if e[0] in ("thread/read", "turn/start")] == (
        [["thread/read", THREAD]] * len(steps) + [["turn/start", thread]]), trace
    job = jobs(root)[1]
    assert (job["phase"], job["owner"], job["turn"]) == ("running", "worker1", "turn-" + thread), job
    payload = json.loads((root / (thread + ".jsonl")).read_text().splitlines()[1])["payload"]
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
    assert all(t != THREAD for method, t in events(root)[len(trace):]), events(root)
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
