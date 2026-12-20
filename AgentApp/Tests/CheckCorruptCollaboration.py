"""Exercise real startup, inbox, numbering and dispatch recovery with damaged ticket files."""
import json
import os
from pathlib import Path
from TestModelFixture import offline_profile
import subprocess
import sys
import tempfile
import time
import traceback

from CheckQueuedDispatchRecovery import drive, events, jobs, probes, read, seed, server, write


def exercise_turn(root, thread, params, send, tool_result, wait):
    try:
        event = json.loads(params["toolOutput"]["output"])
        assert (event["number"], event["responder"]) == (1, "worker1"), event
        turn = "healthy-turn"
        send({"method": "turn/started", "params": {"threadId": thread,
              "turn": {"id": turn, "status": "inProgress", "items": []}}})
        send({"id": "ready-healthy", "method": "fixture/barrier", "params": {}})
        wait("ready-healthy")
        order = tool_result(thread, turn, "inbox", "collaboration_inbox", {"number": 1})
        assert order["status"] == "accepted", order
        created = tool_result(thread, turn, "child", "collaboration_request",
                              {"action": "create", "peer": "worker2", "title": "Verify",
                               "acceptance": "Check the result"})
        assert created["number"] == 100 and not created["existing_ticket"], created
        send({"id": "done-healthy", "method": "fixture/barrier", "params": {}})
    except Exception:
        (root / "fixture-error").write_text(traceback.format_exc(), encoding="utf-8")


def check_graph(agent, host, root):
    seed(root)
    profile = root / "profile"
    orders = profile / "collaborations"
    source = read(orders / "2.json")
    main = source["requester"]

    def order(number, requester=main, responder="worker2", **extra):
        history = [dict(event, actor=actor, operation=f"{number}-{i}")
                   for i, (event, actor) in enumerate(zip(source["events"], (requester, responder)))]
        return dict(source, number=number, requester=requester, responder=responder, events=history, **extra)

    (orders / "2.json").write_bytes(b"{")
    (orders / "other.json").write_bytes(b"not JSON")
    (orders / "001.json").write_bytes(b"{")  # Never mask a valid canonical ticket.
    (orders / "077.json").write_bytes(b"{")
    maximum = (1 << 63) - 1
    (orders / f"{maximum}.json").write_bytes(b"{")
    for n in (3, 4):
        duplicate = order(n)
        duplicate["events"][0]["operation"] = "ambiguous"
        write(orders / f"{n}.json", duplicate)
    write(orders / "5.json", order(5, "worker2", "worker1", parentNumber=3, parentRevision=2))
    write(orders / "6.json", order(6, "worker1", "worker2", parentNumber=5, parentRevision=2))
    write(orders / "7.json", order(7, repairTurns=[{"revision": 2}]))
    write(orders / "8.json", order(8, parentNumber=1, parentRevision=99))
    write(orders / "9.json", order(9))
    child = order(10, "worker2", "worker1", parentNumber=9, parentRevision=2)
    child["events"][1]["action"] = "sign"
    write(orders / "10.json", child)
    # Workflow validation fails before DecodeRecord reads origin. Never let
    # the signer mistake the remaining ticket for a standalone assignment.
    origin = dict(thread="source-thread", turn="source-turn", userRequest="Implement and test")
    delivery = order(11, responder="worker1", origin=origin)
    delivery["events"].append(dict(action="deliver", actor="worker1", note="Implemented", operation="11-2",
                                   paths=[], createdMs=20, received=True))
    write(orders / "11.json", delivery)
    write(orders / "12.json", order(12, origin=dict(origin, userRequest=""), workflow={}))
    write(orders / "13.json", order(13, "worker1", "worker2", parentNumber=11, parentRevision=2))
    controls = {"14.json": order(14, origin=origin, project="retired"),
                "15.json": order(15, origin=origin, requester="different-requester"),
                "16.json": order(16, origin=dict(origin, thread="another-thread")),
                "17.json": order(17, origin=dict(origin, turn="another-turn"))}
    for name, control in controls.items():
        control["events"].append(dict(action="withdraw", actor=control["requester"], operation=name,
                                      paths=[], createdMs=30, received=True))
        write(orders / name, control)
    projects = read(profile / "projects.json")
    write(profile / "projects.json", dict(projects, removedIds=["retired"]))
    write(orders / "99.json", order(99, "old-main", "old-worker", project="retired", version=100))
    before = {p: p.read_bytes() for p in orders.glob("*.json") if p.name != "1.json"}
    queued = dict(owner="worker2", number=2, revision=2, kind="execute", phase="starting",
                  turn="", awaitingAdmission=True, eventId="preserve", detail="awaiting slot")
    finished = dict(owner="worker1", number=7, revision=2, kind="execute", turn="old-turn", unfinished=False)
    write(profile / "collaboration-dispatch.json", dict(version=1, jobs=[queued], turns=[finished]))
    env = dict(os.environ, AGENTAPP_DATA_DIR=offline_profile(profile), AGENTAPP_CODEX_EXE=str(host),
               AGENTAPP_PYTHON=sys.executable,
               AGENT_PROTOCOL_DIR=str(root), AGENT_PROTOCOL_PYTHON=sys.executable,
               AGENT_PROTOCOL_SCRIPT=str(Path(__file__).with_name("ExecutionProtocolServer.py").resolve()),
               AGENT_CORRUPT_COLLABORATION="1", QT_QPA_PLATFORM="offscreen", QT_FORCE_STDERR_LOGGING="1")
    log = root / "launch.log"
    with log.open("wb") as output:
        app = subprocess.Popen([str(agent)], env=env, cwd=root, stdout=output, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 55
            while app.poll() is None and time.monotonic() < deadline:
                if (root / "fixture-error").exists():
                    raise AssertionError((root / "fixture-error").read_text(encoding="utf-8"))
                if (root / "done-healthy").exists():
                    break
                time.sleep(.05)
            else:
                raise AssertionError((app.poll(), log.read_bytes()[-3000:]))
        finally:
            if app.poll() is None:
                app.kill()
            app.wait(timeout=6)
    isolation = read(profile / "collaboration-quarantine.json")
    assert isolation["numbers"] == [*range(2, 14), 77, 99, maximum], isolation
    assert set(isolation["files"]) == {p.name for p in before} - controls.keys(), isolation
    assert all(p.read_bytes() == data for p, data in before.items())
    assert jobs(root)[2] == queued, jobs(root)
    assert read(orders / "100.json")["parentNumber"] == 1
    assert b"collaborations/99.json" in log.read_bytes()
    print("PASS: isolated damaged groups and dependencies, preserved unrelated work, files, queue and numbering")


def detached_server(root):
    # A damaged ticket is not evidence that its native execution stopped.
    # The serial slot can only be released by reading the exact terminal turn.
    detached, = [t for m, t in events(root) if m == "turn/start"]
    assert detached.startswith("worker1-"), detached

    def read_thread(method, params):
        thread = params["threadId"]
        if thread != detached:
            return None
        if method == "thread/turns/list":
            assert params["itemsView"] == "notLoaded" and params["sortDirection"] == "desc"
            terminal = dict(read(root / (thread + ".json")), status="interrupted", items=[], itemsView="notLoaded")
            return {"result": {"data":[terminal], "nextCursor":None}}
        assert method == "thread/read" and params["includeTurns"] is False
        return {"result": {"thread": {"id": thread, "status": {"type": "idle"}, "turns": []}}}
    server(root, read_thread)


def check_waiting(agent, host, root):
    seed(root)
    profile = root / "profile"
    orders = profile / "collaborations"
    # One signed child cannot stand in for the other, whose parent link was
    # lost along with the rest of the file. Independent ticket #2 may run.
    history = [dict(action=action, actor="worker1" if i in (0, 3) else "worker2",
                    operation=f"child-{i}", note="Checked", paths=[], received=True, createdMs=i+1)
               for i, action in enumerate(("create", "accept", "deliver", "sign"))]
    write(orders / "3.json", dict(read(orders / "2.json"), number=3, parentNumber=1,
                                  parentRevision=2, requester="worker1", events=history))
    (orders / "4.json").write_bytes(b"{")
    waiting = dict(owner="worker1", number=1, revision=2, kind="execute", phase="waiting", waitingFor=[4])
    write(profile / "collaboration-dispatch.json", dict(version=1, jobs=[waiting], turns=[]))
    drive(agent, host, root, "waiting", "turn-start-any")
    state = jobs(root)
    assert state[1]["phase"] == "waiting" and state[1]["waitingFor"] == [4], state
    assert state[2]["phase"] == "running", state
    print("PASS: truncated dependency did not wake its parent or block independent work")


def check_restart(agent, host, root):
    seed(root)
    profile = root / "profile"
    journal = profile / "collaboration-dispatch.json"
    first = profile / "collaborations/1.json"
    drive(agent, host, root, "before", "turn-start-worker1", "thread-start-worker2")
    provisional, = [t for m, t in events(root) if m == "thread/start" and t.startswith("worker2-")]
    running = jobs(root)[1]
    tail, = [row for row in read(journal)["turns"] if row["number"] == 1]
    assert running["phase"] == "running" and tail["unfinished"], (running, tail)
    original = first.read_bytes()
    first.write_bytes(b"{")
    drive(agent, host, root, "damaged", "turn-start-worker2", continue_ticket=1, script=__file__)
    assert first.read_bytes() == b"{" and read(profile / "collaboration-quarantine.json")["numbers"] == [1]
    assert jobs(root)[1] == running and tail in read(journal)["turns"]
    assert jobs(root)[2]["phase"] == "running"
    assert probes(root, "damaged", provisional) == ["thread/turns/list", "thread/read"]
    trace = events(root)
    assert trace.count(["thread/queue/list", provisional]) == 1 and ["thread/resume", provisional] not in trace, trace
    replacement, = [t for m, t in trace if m == "turn/start" and t.startswith("worker2-")]
    assert replacement != provisional and jobs(root)[2]["turn"] == "turn-" + replacement, trace
    calls = [(method, thread.split("-")[0]) for method, thread in events(root)
             if method in ("turn/start", "thread/turns/list", "thread/read", "thread/resume") and thread.split("-")[0] == "worker1"]
    assert calls == [("turn/start", "worker1"), ("thread/turns/list","worker1"), ("thread/read", "worker1")], events(root)
    first.write_bytes(original)
    drive(agent, host, root, "restored", "thread-resume-worker1", "thread-resume-worker2")
    assert read(profile / "collaboration-quarantine.json")["files"] == []
    starts = [thread.split("-")[0] for method, thread in events(root) if method == "turn/start"]
    assert starts == ["worker1", "worker2"], events(root)
    print("PASS: retained in-flight journal, ran healthy work, rechecked repaired ticket without resubmission")


def main(agent, host):
    scratch = tempfile.TemporaryDirectory(prefix="agent-quarantine-")
    try:
        check_graph(agent, host, Path(scratch.name).resolve() / "graph")
        check_waiting(agent, host, Path(scratch.name).resolve() / "waiting")
        check_restart(agent, host, Path(scratch.name).resolve() / "restart")
    finally:
        # After a simulated crash the relay exits on EOF. Windows keeps its
        # working directory locked until the last subprocess handle closes.
        deadline = time.monotonic() + 8
        while True:
            try:
                scratch.cleanup()
                break
            except PermissionError:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(.1)


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        detached_server(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]))
    else:
        main(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:]))
