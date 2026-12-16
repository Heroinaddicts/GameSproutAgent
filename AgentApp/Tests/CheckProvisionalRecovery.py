"""Exercise independent provisional-thread recoveries in one offscreen host."""
from collections import Counter
import json
import os
from pathlib import Path
import sys
import uuid

from CheckQueuedDispatchRecovery import drive, events, jobs, probes, read, seed, server, submitted_event, write
from NativeHistoryFixture import UnavailableHistory
from NativeQueueFixture import message_id


QUEUE, PAGE, META = "thread/queue/list", "thread/turns/list", "thread/read"
CASES = {
    "missing": [PAGE, META],
    "queue-denied": [],
    "ambiguous-queue": [],
    "wrong-code": [PAGE],
    "other-thread": [PAGE, META],
    "still-loaded": [PAGE, META],
    "mixed-reply": [PAGE, META],
    "pending": [PAGE, META],
    "listed-input": [],
    "cancelled-owner": [PAGE, META],
}


class Case:
    def __init__(self, label, number):
        self.label = label
        self.number = number
        self.actor = f"worker{number}"
        self.project = f"project-{number}"
        self.main = str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), self.project))
        self.thread = str(uuid.uuid5(uuid.NAMESPACE_OID, label))
        self.draft = f"unsent draft for {self.actor}, never a dispatch input"
        self.replace = label in ("missing", "cancelled-owner")
        method = "thread-resume" if label == "listed-input" else "thread-queue-list"
        self.fence = f"{method}-{self.actor}"
        self.settled = f"settled-{self.actor}"


# Number 1 is reserved for the cancelled predecessor in the last project.
MATRIX = {label: Case(label, number) for number, label in enumerate(CASES, 2)}


def override(case, method):
    label, thread = case.label, case.thread
    if label == "queue-denied" and method == QUEUE:
        # A matching description inside a different server error grants no authority.
        return {"error": dict(UnavailableHistory("thread/resume", thread).error, code=-32001)}
    if label == "ambiguous-queue" and method == QUEUE:
        return {"result": dict(manualStart=True, data=[], nextCursor="more")}
    if label == "wrong-code" and method == PAGE:
        return {"error": dict(UnavailableHistory(PAGE, thread).error, code=-32602)}
    if method == META:
        if label == "other-thread":
            return {"error": UnavailableHistory(META, MATRIX["missing"].thread).error}
        present = {"thread": dict(id=thread, turns=[], status={"type": "idle"})}
        if label == "still-loaded":
            return {"result": present}
        if label == "mixed-reply":
            return {"result": present, "error": UnavailableHistory(META, thread).error}


def serve(root, label):
    by_thread = {c.thread: c for c in MATRIX.values()}
    fences = {f"{label}-{c.fence}": c for c in MATRIX.values()}

    def interleave(request, send):
        method = request.get("method")
        if not method and request["id"] in fences:
            # FinishRestore drains deferred messages before applying a failed open.
            # Fence the next traversal separately for every actor.
            case = fences[request["id"]]
            send({"id": f"{label}-{case.settled}", "method": "fixture/barrier", "params": {}})
        params = request.get("params", {})
        thread = params.get("threadId")
        if thread not in by_thread:
            return request
        case = by_thread[thread]
        if case.label == "listed-input" and method == "thread/resume":
            # The store disappears after list returned a valid, owned input.
            # No queuedSubmissionId was persisted locally before the crash.
            (root / (thread + ".json")).unlink()
        if method == PAGE:
            assert params == dict(threadId=thread, limit=1, sortDirection="desc", itemsView="notLoaded"), params
        elif method == META:
            assert params["includeTurns"] is False
        if method.startswith("thread/queue/"):
            with (root / "queue.jsonl").open("a", encoding="utf-8") as out:
                print(json.dumps([thread, method]), file=out)
        response = override(case, method)
        if response is None:
            return request
        if method in (PAGE, META):
            # The default server records the other reads in this same stream.
            with (root / "probes.jsonl").open("a", encoding="utf-8") as out:
                print(json.dumps([label, method, thread]), file=out)
        send({"id": request["id"], **response})
        if method == QUEUE:
            send({"id": f"{label}-{case.fence}", "method": "fixture/barrier", "params": {}})
        return None

    server(root, interleave=interleave)


def prepare(root, cases):
    seed(root)
    profile = root / "profile"
    orders = profile / "collaborations"
    template = read(orders / "1.json")
    for number in (1, 2):
        (orders / f"{number}.json").unlink()
    projects, sessions, selected = [], [], {}
    stopped, queued = {}, {}
    for c in cases:
        directory = root / "project" / c.project
        directory.mkdir()
        projects.append(dict(id=c.project, name=c.label, path=directory.as_posix()))
        selected[c.project] = c.main
        for actor in (c.main, c.actor):
            sessions.append(dict(id=actor, name=actor, projectId=c.project, parentSessionId="" if actor == c.main else c.main,
                                 responsibility=actor, relativeDirectories=["."]))
        sessions[-1].update(threadId=c.thread, provisional=True, unconfirmedInput=c.draft)
        if c.label == "pending":
            sessions[-1]["queuedSubmissionId"] = uuid.uuid4().hex
        if c.label == "listed-input":
            write(root / (c.thread + ".json"), {})
            queued[c.thread] = dict(id=uuid.uuid4().hex, clientUserMessageId=message_id(c.actor, c.thread, c.draft, str(uuid.uuid4())),
                                    input=[dict(type="text", text=c.draft)], responsesapiClientMetadata=None)
        if c.label == "cancelled-owner":
            stopped = dict(number=1, revision=2, kind="execute", owner=c.actor, phase="blocked", title="Ticket 1",
                           turn="", awaitingAdmission=False, admissionCancelled=True, eventId=str(uuid.uuid4()))
            write(profile / "collaboration-dispatch.json", dict(version=1, jobs=[stopped], turns=[]))
        for n in ([1, c.number] if c.label == "cancelled-owner" else [c.number]):
            history = [dict(event, actor=actor, operation=f"{event['action']}-{n}", createdMs=2*n+i)
                       for i, (event, actor) in enumerate(zip(template["events"], (c.main, c.actor)))]
            write(orders / f"{n}.json", dict(template, number=n, title=f"Ticket {n}", project=c.project,
                                             requester=c.main, responder=c.actor, events=history))
    # Each project has one eligible worker. Both successful turns must stay running.
    write(profile / "projects.json", dict(version=1, activeProject=cases[0].project, executionMode="parallel", projects=projects))
    write(profile / "sessions.json", dict(version=1, selected=selected, sessions=sessions))
    if queued:
        write(root / "peer-queue.json", queued)
    return {s["id"]: s for s in sessions}, stopped, queued


def check(agent, host, root, cases):
    initial, stopped, queued = prepare(root, cases)
    profile = root / "profile"
    orders = profile / "collaborations"
    originals = {p: read(p) for p in orders.glob("*.json")}
    markers = [m for c in cases for m in (c.fence, c.settled)]
    markers.extend(f"turn-start-{c.actor}" for c in cases if c.replace)
    drive(agent, host, root, "batch", *markers, script=__file__)

    queue = [json.loads(s) for s in (root / "queue.jsonl").read_bytes().splitlines()]
    assert sorted(queue) == sorted([c.thread, QUEUE] for c in cases), queue
    trace = events(root)
    assert [t for m, t in trace if m == "thread/resume"] == list(queued), trace
    assert read(root / "peer-queue.json", {}) == queued
    if queued:
        listed, = (root / "peer-queue.jsonl").read_bytes().splitlines()
        c = MATRIX["listed-input"]
        assert json.loads(listed) == dict(method=QUEUE, actor=c.actor, thread=c.thread, id=queued[c.thread]["id"])
    assert {p: read(p) for p in orders.glob("*.json")} == originals
    saved = {s["id"]: s for s in read(profile / "sessions.json")["sessions"]}
    current = jobs(root)
    if stopped:
        assert all(current[1].get(k) == v for k, v in stopped.items()), current
        assert not current[1].get("missingThreadId"), current
    submitted = read(profile / "project-execution.json", {}).get("submitted", [])
    expected = [saved[c.actor]["threadId"] for c in cases if c.replace]
    assert len(set(expected)) == len(expected)
    for method in ("thread/start", "turn/start"):
        assert Counter(t for m, t in trace if m == method) == Counter(expected), trace
    assert Counter(e["thread"] for e in submitted) == Counter(expected), submitted
    for c in cases:
        observed = probes(root, "batch", c.thread)
        assert observed == CASES[c.label], (c.label, observed)
        session, job = saved[c.actor], current[c.number]
        assert session["projectId"] == c.project and session["unconfirmedInput"] == c.draft, session
        assert job["owner"] == c.actor and job["revision"] == 2, job
        if not c.replace:
            assert session["threadId"] == c.thread and session["provisional"], session
            assert session.get("queuedSubmissionId") == initial[c.actor].get("queuedSubmissionId"), session
            assert job["phase"] == "blocked" and job["awaitingAdmission"] and not job["turn"], job
            assert not job.get("missingThreadId") and not job["eventId"], job
        else:
            new = session["threadId"]
            assert new.startswith(c.actor + "-"), session
            turn, payload = submitted_event(root, new)
            order = json.loads(payload["output"])
            assert (order["number"], order["revision"], order["kind"], order["responder"]) == (c.number, 2, "execute", c.actor)
            assert order["event_id"] == job["eventId"] and all(x.draft not in payload["output"] for x in cases), order
            assert job["phase"] == "running" and job["turn"] == turn and not job["awaitingAdmission"], job
            entry, = [e for e in submitted if e["thread"] == new]
            assert (entry["project"], entry["actor"], entry["owner"], entry["turn"]) == (c.project, c.actor, c.actor, turn), entry
        print(f"{c.label}: {observed}, {job['phase']} in {c.project}", flush=True)


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        serve(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]), os.environ["AGENT_QUEUE_FIXTURE_PASS"])
    else:
        agent, host, scratch = (Path(p).resolve() for p in sys.argv[1:4])
        os.environ["AGENTAPP_PYTHON"] = sys.executable
        cases = [MATRIX[label] for label in (sys.argv[4:] or CASES)]
        check(agent, host, scratch / uuid.uuid4().hex[:12], cases)
