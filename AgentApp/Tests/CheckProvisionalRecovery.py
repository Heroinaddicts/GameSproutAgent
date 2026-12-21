"""Exercise independent provisional-thread recoveries in one offscreen host."""
from collections import Counter
import json
import os
import shutil
from pathlib import Path
import sys
import uuid

from CheckQueuedDispatchRecovery import drive, events, jobs, probes, read, seed, server, submitted_event, write
from NativeHistoryFixture import UnavailableHistory
from NativeQueueFixture import message_id
from TestPluginFixture import temporary_plugins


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
    if label in ("listed-warm","listed-cold"):
        c = MATRIX["listed-input"]
        fences[f"{label}-thread-queue-list-{c.actor}"] = c

    def interleave(request, send):
        method = request.get("method")
        if not method and request["id"] in fences:
            # FinishRestore drains deferred messages before applying a failed open.
            # Fence the next traversal separately for every actor.
            case = fences[request["id"]]
            suffix = "second" if label=="listed-warm" and "queue-list" in request["id"] else case.settled
            send({"id": f"{label}-{suffix}", "method": "fixture/barrier", "params": {}})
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
        draft = dict(id=str(uuid.uuid4()),threadId=c.thread,submissionId=uuid.uuid4().hex if c.label=="pending" else "",
                     text=c.draft,skills=[],skillSpans=[])
        sessions[-1].update(threadId=c.thread, provisional=True, drafts=[draft])
        if draft["submissionId"]:
            sessions[-1].update(taskThread=c.thread,pendingTasks={draft["submissionId"]:uuid.uuid4().hex+uuid.uuid4().hex})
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
        assert session["projectId"] == c.project and session["drafts"] == initial[c.actor]["drafts"], session
        assert job["owner"] == c.actor and job["revision"] == 2, job
        if not c.replace:
            assert session["threadId"] == c.thread and session["provisional"], session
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


def reopen(agent, host, driver, root):
    case = MATRIX["listed-input"]
    initial, _, queued = prepare(root,[case])
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent/"Logic/Module",plugins/"Logic/Module",
                    ignore=shutil.ignore_patterns("*.pdb","*.lib"))
    (plugins/"Logic/View").mkdir()
    shutil.copy2(driver, plugins/"Logic/View")
    profile = root/"profile"
    order = profile/"collaborations"/f"{case.number}.json"
    original = read(order)
    for label, marker, expected in (("listed-warm","second",2),("listed-cold",case.settled,3)):
        # The second open and the cold restore both encounter a missing native
        # store. The first open already proved a queue row exists for this ID.
        drive(agent,host,root,label,marker,script=__file__,plugins=plugins)
        assert not (root/(case.thread+".json")).exists()
        assert not probes(root,label,case.thread)
        assert read(root/"peer-queue.json")==queued and read(order)==original
        assert [json.loads(s) for s in (root/"queue.jsonl").read_bytes().splitlines()]==[[case.thread,QUEUE]]*expected
        listed, = (root/"peer-queue.jsonl").read_bytes().splitlines()
        assert json.loads(listed)==dict(method=QUEUE,actor=case.actor,thread=case.thread,id=queued[case.thread]["id"])
        assert [r for r in events(root) if r[0] in ("turn/start","thread/start","thread/resume")]==[
            ["thread/resume",case.thread]],events(root)
        evidence, = (profile/"native-queue-evidence").glob("*.json")
        assert read(evidence)==dict(version=1,project=case.project,actor=case.actor,thread=case.thread,
                                   submission=queued[case.thread]["id"])
        sessions = read(profile/"sessions.json")
        worker, = [row for row in sessions["sessions"] if row["id"]==case.actor]
        assert sessions["selected"][case.project]==case.actor
        assert worker["threadId"]==case.thread and worker["provisional"]
        assert worker["drafts"]==initial[case.actor]["drafts"]
        job = jobs(root)[case.number]
        assert job["phase"]=="blocked" and job["awaitingAdmission"] and not job["turn"], job
        assert not job.get("missingThreadId") and not job["eventId"]
        assert not read(profile/"project-execution.json",{}).get("submitted")
        print(f"{label}: {expected} opens, original queue and draft intact, zero resubmissions",flush=True)


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        serve(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]), os.environ["AGENT_QUEUE_FIXTURE_PASS"])
    else:
        agent, host, scratch = (Path(p).resolve() for p in sys.argv[1:4])
        os.environ["AGENTAPP_PYTHON"] = sys.executable
        driver = Path(sys.argv[4]).resolve()
        cases = [MATRIX[label] for label in (sys.argv[5:] or CASES)]
        check(agent,host,scratch / uuid.uuid4().hex[:12],cases)
        if MATRIX["listed-input"] in cases:
            reopen(agent,host,driver,scratch / uuid.uuid4().hex[:12])
