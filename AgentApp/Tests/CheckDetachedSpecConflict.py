"""An idle thread can release a serial slot without confirming conflicting native identities."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
import threading
import time
import uuid

from CheckMissingRolloutRecovery import THREAD, TURN, seed_projects
from CheckQueuedDispatchRecovery import drive, events, jobs, read, seed, server, submitted_event, write
from NativeHistoryFixture import UnavailableHistory
from TestPluginFixture import temporary_plugins


SUBMISSION = "7bf263d466414de9a519e31e460091cb"
OTHER = "q-other-turn"


def binding(root, turn):
    key = json.dumps(["q", "worker2", THREAD, turn], separators=(",", ":")).encode()
    return root / "profile/native-spec-bindings" / (hashlib.sha256(key).hexdigest() + ".json")


def serve_single(root):
    def reply_after_send(request, send):
        # Keep native absence unconfirmed until the ordinary Send guard was exercised.
        while not (root / "single-guarded").exists():
            time.sleep(.01)
        send({"id":request["id"], "error":UnavailableHistory("thread/read", THREAD).error})

    def observe(request, send):
        method = request.get("method")
        if method in ("thread/turns/list", "thread/read", "turn/start", "thread/queue/add", "thread/queue/start"):
            params = request["params"]
            with (root / "single-rpc.jsonl").open("a", encoding="utf-8") as out:
                print(json.dumps([method, params.get("threadId")]), file=out)
            assert params["threadId"] == THREAD
            if method == "thread/read":
                assert params["includeTurns"] is False
                threading.Thread(target=reply_after_send, args=(request, send), daemon=True).start()
                return None
            assert method == "thread/turns/list"
        return request

    server(root, interleave=observe)


def single_session(agent, host, root, driver):
    print(f"Single session without a thread: {root}", flush=True)
    seed(root)
    profile = root / "profile"
    for number in (1, 2):
        (profile / f"collaborations/{number}.json").unlink()
    index = profile / "sessions.json"
    data = read(index)
    main, = [row for row in data["sessions"] if row["id"] == data["selected"]["p"]]
    main.update(threadId="", drafts=[dict(id=str(uuid.uuid4()),threadId="",submissionId="",text="saved draft",skills=[],skillSpans=[])])
    data["sessions"] = [main]
    write(index, data)
    journal = profile / "project-execution.json"
    write(journal, dict(version=1, submitted=[dict(project="p", actor=main["id"], owner=main["id"],
                                                   thread=THREAD, turn="", ephemeral=False)]))
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    (plugins / "Logic/View").mkdir()
    shutil.copy2(driver, plugins / "Logic/View")
    drive(agent, host, root, "single", "guarded", "released", plugins=plugins, script=__file__)
    calls = [json.loads(row) for row in (root / "single-rpc.jsonl").read_bytes().splitlines()]
    assert calls == [["thread/turns/list", THREAD], ["thread/read", THREAD]], calls
    assert not read(journal)["submitted"] and not jobs(root)
    after, = read(index)["sessions"]
    assert after["id"] == main["id"] and after["drafts"] == main["drafts"]
    assert not after["drafts"][0]["submissionId"] and not any(m == "turn/start" for m, t in events(root))
    print("Verified double absence releases the old slot, preserving the draft without sending", flush=True)


def serve(root, label):
    seen = set()
    done = root / (label + "-settled")

    def observe(request, send):
        # The peer's "any" barrier follows the actor-specific turn/start barrier.
        # A second history query instead is a failure, not a reason to wait 40 s.
        if request.get("id") == label + "-turn-start-any" and "method" not in request:
            assert request["error"]["code"] == -32601
            done.touch()
        return request

    def read_thread(method, params):
        assert params["threadId"] == THREAD
        if method in seen:
            write(root / "repeated-probe.json", {"method":method})
            done.touch()
            return {"error":{"code":-32603, "message":"duplicate recovery probe"}}
        seen.add(method)
        if method == "thread/turns/list":
            assert params["sortDirection"] == "desc" and params["itemsView"] == "notLoaded" and not params.get("cursor")
            rows = [dict(id=turn, status="completed", itemsView="notLoaded", items=[], clientTurnId=claim)
                    for turn, claim in [(OTHER, SUBMISSION if label == "conflict" else "other"), (TURN, SUBMISSION)]]
            reply = {"data":rows, "nextCursor":None}
        else:
            assert method == "thread/read" and params["includeTurns"] is False
            reply = {"thread":{"id":THREAD, "turns":[], "status":{"type":"idle"}}}
        with (root / "reads.jsonl").open("a", encoding="utf-8") as out:
            print(json.dumps({"method":method, "params":params, "result":reply}), file=out)
        return {"result":reply}

    server(root, read_thread, interleave=observe)


def check(agent, host, root, label):
    print(f"Detached spec {label}: {root}", flush=True)
    seed_projects(root, "missing")
    journal = root / "profile/project-execution.json"
    before, = read(journal)["submitted"]
    assert before == dict(project="q", owner="worker2", actor="worker2", thread=THREAD, turn="")
    pending = binding(root, "")
    pending.parent.mkdir()
    claim = dict(version=1, project="q", actor="worker2", thread=THREAD, turn="", revision=0,
                 submission=SUBMISSION, requestHash=hashlib.sha256(b"fixture request").hexdigest())
    write(pending, claim)
    original = pending.read_bytes()

    def check_binding():
        if label == "conflict":
            assert pending.read_bytes() == original, "Ambiguous pending binding changed"
            assert not binding(root, TURN).exists(), "Ambiguous older turn was confirmed"
        else:
            # Positive control: a wrong file key or an ignored pending record cannot pass.
            assert not pending.exists() and read(binding(root, TURN)) == dict(claim, turn=TURN)
        assert not binding(root, OTHER).exists(), "Wrong native turn received the binding"

    drive(agent, host, root, label, "settled", script=__file__)
    trace = events(root)
    check_binding()
    assert not (root / "repeated-probe.json").exists(), ("Idle Q kept the global slot", trace)
    assert (root / (label + "-turn-start-worker1")).exists()
    thread, = [t for method, t in trace if method == "turn/start"]
    assert thread.startswith("worker1-")
    assert [row for row in trace if row[1] == THREAD or row[0] == "turn/start"] == [
        ["thread/turns/list", THREAD], ["thread/read", THREAD], ["turn/start", thread]], trace
    current, = read(journal)["submitted"]
    turn, item = submitted_event(root, thread)
    assert (current["project"], current["actor"], current["owner"], current["thread"], current["turn"]) == (
        "p", "worker1", "worker1", thread, turn)
    job = jobs(root)[1]
    order = json.loads(item["output"])
    assert job["phase"] == "running" and job["turn"] == turn
    assert (order["number"], order["responder"], order["event_id"]) == (1, "worker1", job["eventId"])
    if label == "conflict":
        drive(agent, host, root, "reopen", "thread-resume-worker1")
        check_binding()
        assert not read(journal)["submitted"]
        assert jobs(root)[1]["phase"] == "blocked" and jobs(root)[1]["turn"] == turn
        assert not any(t == THREAD or m == "turn/start" for m, t in events(root)[len(trace):])
    print(f"Verified {label}: no replay, P started exactly once", flush=True)


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        root = Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"])
        label = os.environ["AGENT_QUEUE_FIXTURE_PASS"]
        if label == "single":
            serve_single(root)
        else:
            serve(root, label)
    else:
        agent, host, scratch = (Path(p).resolve() for p in sys.argv[1:4])
        os.environ["AGENTAPP_PYTHON"] = sys.executable
        root = scratch / uuid.uuid4().hex[:12]
        if "--single" not in sys.argv[4:]:
            for label in ("conflict", "unique"):
                check(agent, host, root / label, label)
        if len(sys.argv) > 4:
            single_session(agent, host, root / "single", Path(sys.argv[4]).resolve())
