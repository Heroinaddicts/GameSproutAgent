"""Select Q while a detached RPC is pending, then explicitly recheck during resume."""
import json
import os
from pathlib import Path
import shutil
import sys
import threading
import time
import uuid

from CheckMissingRolloutRecovery import THREAD, TURN, seed_projects
from CheckQueuedDispatchRecovery import drive, events, jobs, probes, read, server, submitted_event, write
from TestPluginFixture import temporary_plugins


def interleaver(root):
    pending = None
    steps = iter([("thread/turns/list", "detached", "opened"), ("thread/resume", "resume", "rechecked")])
    step = next(steps)

    def fence(phase, action, send):
        # A cold config read in P may lag the first recovery timer in Q.
        # Do not signal the view until P has acknowledged its thread/start.
        while not (root / "interleave-thread-start-worker1").exists():
            time.sleep(.01)
        other, = [t for m, t in events(root) if m == "thread/start" and t.startswith("worker1-")]
        (root / ("hold-" + phase)).touch()
        # The view performs the actual API call before writing this marker.
        # The request/response fence then drains all preceding client writes.
        while not (root / ("interleave-" + action)).exists():
            time.sleep(.01)
        # A connection-wide request is intentionally deferred during resume.
        # Fence on P, already open and independent of the held snapshot in Q.
        send({"id": "drain-" + action, "method":"fixture/barrier", "params":{"threadId":other}})

    def handle(request, send):
        nonlocal pending, step
        method = request.get("method")
        params = request.get("params", {})
        target = params.get("threadId") == THREAD
        config = method == "config/read" and Path(params["cwd"]).resolve() == (root / "q").resolve()
        if pending and request["id"] == "drain-" + step[2]:
            assert request["error"]["code"] == -32601
            (root / ("drained-" + step[1])).touch()
            reply_to, pending = pending, None
            step = next(steps, None)
            return reply_to
        if pending and (target or config or method == "turn/start"):
            # Keep the offending RPC visible even if the transport is restarted.
            write(root / "overlap.json", {"during":step[1], "method":method})
            raise AssertionError("Concurrent native work before the held probe drained")
        if step and target and method == step[0]:
            pending = request
            threading.Thread(target=fence, args=(step[1], step[2], send), daemon=True).start()
            return None
        return request
    return handle


def main(agent, host, driver, scratch):
    root = scratch / uuid.uuid4().hex[:12]
    seed_projects(root, "known-turn")
    write(root / (THREAD + ".json"), {"id":TURN, "status":"completed", "items":[
        {"type":"agentMessage", "id":"answer", "text":"restored evidence"}]})
    plugins = temporary_plugins(root)
    shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module",
                    ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    (plugins / "Logic/View").mkdir()
    shutil.copy2(driver, plugins / "Logic/View")
    drive(agent, host, root, "interleave", "opened", "rechecked", "restored",
          "thread-resume-worker2", "turn-start-worker1", plugins=plugins, script=__file__)
    assert not (root / "overlap.json").exists()
    assert all((root / ("drained-" + step)).exists() for step in ("detached", "resume"))
    # The superseded detached RPC drains without its metadata follow-up.
    # Foreground restoration reads the header and body once each.
    assert probes(root, "interleave", THREAD) == ["thread/turns/list", "thread/turns/list", "thread/items/list"]
    trace = events(root)
    assert trace.count(["thread/resume", THREAD]) == 1
    started, = [thread for method, thread in trace if method == "turn/start"]
    assert started.startswith("worker1-")
    turn, item = submitted_event(root, started)
    assert json.loads(item["output"])["number"] == 1 and jobs(root)[1]["turn"] == turn
    journal = root / "profile/project-execution.json"
    entry, = read(journal)["submitted"]
    assert (entry["project"], entry["actor"], entry["thread"], entry["turn"]) == ("p", "worker1", started, turn)
    drive(agent, host, root, "reopen", "thread-resume-worker1")
    assert [thread for method, thread in events(root) if method == "turn/start"] == [started]
    assert jobs(root)[1]["phase"] == "blocked" and not read(journal)["submitted"]
    print(f"Verified detached probe, foreground restore, one admission and no replay in {root}")


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        root = Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"])
        server(root, interleave=interleaver(root))
    else:
        main(*(Path(p).resolve() for p in sys.argv[1:]))
