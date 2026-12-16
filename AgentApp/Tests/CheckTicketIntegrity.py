"""Offline dynamic tool write failure and bound ticket history, including a second desktop process."""
import hashlib
import json
import os
from pathlib import Path
from TestModelFixture import offline_profile
import shutil
import subprocess
import tempfile
import sys
import time
import traceback
import uuid

from CheckQueuedDispatchRecovery import jobs, read, seed, write
from CheckOutputLimitRecovery import verify_signed
from NativeHistoryFixture import external_item


def check_write(root, call, phase):
    path = root / "project/example.txt"

    def changes(label):
        row, = call(label, "ticket_get_changes", {"path": path.name})["changes"]
        assert row["path"] == path.name and row["version"] == hashlib.sha256(path.read_bytes()).hexdigest(), row
        write(root / (label + ".json"), row)

    if phase == "initial":
        source = call("read-original", "ticket_read_file", {"path": path.name})
        edit = {"path": path.name, "expected_version": source["version"], "old_text": "original", "new_text": "changed"}
        first = call("first-write", "ticket_apply_patch", edit)
        assert path.read_bytes() == b"changed" and first["status"] == "modified", first
        changes("committed")
        edit.update(expected_version=first["version"], old_text="changed", new_text="second")
        # A Windows reader allows the version check, but prevents QSaveFile's final replacement.
        with path.open("rb") as held:
            failure = json.loads(call("failed-write", "ticket_apply_patch", edit, failed=True))
            assert failure["code"] == "WRITE_FAILED" and held.read() == b"changed", failure
        assert path.read_bytes() == b"changed"
        write(root / "write-error.json", failure)
        changes("after-failure")
    else:
        assert phase == "continue" and path.read_bytes() == b"changed"
        changes("after-restart")
        path.write_bytes(b"external")
        changes("external")


def check_delivery(case, kind, call):
    target = {"number": 1, "revision": 2} if case == "explicit" else {}
    if kind == "execute":
        delivery = dict(target, action="deliver", note="Verified fixture")
        # Invalid targets must not inherit the binding, even after a valid inbox lookup.
        for label, override in (("other-ticket", {"number": 2}), ("invalid-number", {"number": 0}),
                                ("stale-revision", {"revision": 1}),
                                ("wrong-action", {"action": "sign", "number": 1, "revision": 2})):
            call(label, "collaboration_request", dict(delivery, **override), failed=True)
        # A field valid only for reopen fails after the deliver target has been identified.
        error = call("bad-field", "collaboration_request", dict(delivery, delivery_version=1), failed=True)
        assert "delivery_version" in error, error
        call("rejected", "collaboration_request",
             dict(delivery, path_base="project", paths=["not-found.txt"]), failed=True)
        unchanged = call("after-reject", "collaboration_inbox", {"number": 1})
        assert (unchanged["status"], unchanged["revision"], unchanged["delivery_version"]) == ("accepted", 2, 0), unchanged
        result = call("delivered", "collaboration_request", delivery)
        assert (result["number"], result["status"], result["revision"], result["delivery_version"]) == (
            1, "delivered", 3, 1), result
    else:
        assert kind == "review"
        delivery = call("review", "collaboration_inbox", {"number": 1, "delivery_version": 1})
        assert delivery["note"] == "Verified fixture", delivery
        result = call("signed", "collaboration_request", {"number": 1, "revision": 3, "action": "sign"})
        assert (result["number"], result["status"], result["revision"]) == (1, "signed", 4), result


def exercise_turn(root, thread, params, send, tool_result, wait):
    try:
        case, phase = os.environ["AGENT_TICKET_INTEGRITY"], os.environ["AGENT_INTEGRITY_PHASE"]
        envelope = params["toolOutput"]
        event = json.loads(envelope["output"])
        kind = event["kind"]
        turn = uuid.uuid4().hex
        assert phase != "replay" and event["number"] == 1 and params["input"] == [], event
        assert thread == "thread-" + event["responder" if kind == "execute" else "requester"], event
        started = {"id": turn, "status": "inProgress", "items": []}
        send({"method": "turn/started", "params": {"threadId": thread, "turn": started}})
        send({"id": "ready-" + turn, "method": "fixture/barrier", "params": {}})
        wait("ready-" + turn)
        items = [external_item(envelope, "opening")]

        def call(cid, name, arguments, failed=False):
            cid = phase + "-" + cid
            result = tool_result(thread, turn, cid, name, arguments, expect_error=failed)
            from NativeToolsFixture import native_item
            items.append(native_item(cid, name, arguments, result if failed else json.dumps(result), not failed))
            return result

        order = call("order", "collaboration_inbox", {"number": 1})
        assert order["execution_phase"] == "running" and order["revision"] == event["revision"], order
        if case == "write":
            assert kind == "execute" and event["revision"] == 2
            check_write(root, call, phase)
        else:
            check_delivery(case, kind, call)
        result = dict(started, status="completed")
        if case == "write":
            result.update(status="failed", error={"message": "Fixture pause before manual continuation"})
        snapshot = root / (thread + ".json")
        write(snapshot, read(snapshot, []) + [dict(result, items=items)])
        send({"method": "turn/completed", "params": {"threadId": thread, "turn": result}})
        send({"id": f"done-{phase}-{kind}", "method": "fixture/barrier", "params": {}})
    except Exception:
        (root / "fixture-error").write_text(traceback.format_exc(), encoding="utf-8")


def launch(agent, host, root, case, phase):
    print(f"{case}/{phase}: {root}", flush=True)
    env = {**os.environ, "AGENTAPP_DATA_DIR": offline_profile(root / "profile"), "AGENTAPP_CODEX_EXE": str(host),
           "AGENTAPP_PYTHON": sys.executable,
           "AGENT_PROTOCOL_DIR": str(root), "AGENT_PROTOCOL_PYTHON": sys.executable,
           "AGENT_PROTOCOL_SCRIPT": str(Path(__file__).with_name("ExecutionProtocolServer.py").resolve()),
           "AGENT_TICKET_INTEGRITY": case, "AGENT_INTEGRITY_PHASE": phase, "QT_QPA_PLATFORM": "offscreen"}
    command = [str(agent)]
    if phase == "continue":
        command.append("--continue-collaboration=1")
    expected = [f"done-{phase}-execute"]
    if case != "write":
        expected = ["ready-replayed"] if phase == "replay" else expected + ["done-initial-review"]
        command.append(f"--plugin-dir={root.parent / 'plugins'}")
        expected.append(phase + "-projection.json")
    with (root / (phase + ".log")).open("wb") as log:
        app = subprocess.Popen(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 60
            while app.poll() is None and time.monotonic() < deadline:
                if (root / "fixture-error").exists():
                    raise AssertionError((root / "fixture-error").read_text(encoding="utf-8"))
                if all((root / marker).is_file() for marker in expected):
                    break
                time.sleep(.05)
            else:
                missing = [root / marker for marker in expected if not (root / marker).is_file()]
                raise AssertionError(f"Missing {missing}, desktop exit={app.poll()}, see {log.name}")
        finally:
            if app.poll() is None:
                app.kill()
            app.wait(timeout=6)


def history(path):
    return [tuple(row) for row in read(path)]


def check(agent, host, root, case):
    seed(root)
    profile = root / "profile"
    (profile / "collaborations/2.json").unlink()
    (root / "project/example.txt").write_bytes(b"original")
    launch(agent, host, root, case, "initial")
    if case == "write":
        assert jobs(root)[1]["phase"] == "blocked", jobs(root)
        launch(agent, host, root, case, "continue")
        states = [read(root / (name + ".json"))["status"] for name in (
            "committed", "after-failure", "after-restart", "external")]
        assert states == ["modified"] * 3 + ["changed_outside_ticket"], states
        print("Verified write states", states)
        return

    verify_signed(root)
    def projection(phase):
        assert not list((profile / "agent-history").glob("*")), "Native events were mirrored"
        return history(root / (phase + "-projection.json"))
    live = projection("initial")
    index = profile / "sessions.json"
    sessions = read(index)
    sessions["selected"]["p"] = "worker1"
    write(index, sessions)
    launch(agent, host, root, case, "replay")
    verify_signed(root)
    replayed = projection("replay")
    pages = [json.loads(row) for row in (root / "page-requests.jsonl").read_bytes().splitlines()]
    assert any(row["thread"] == "thread-worker1" and row["method"] == "thread/items/list"
               and row["offset"] > 0 for row in pages), pages
    expected = []
    for label, ticket, action in (("other-ticket", 0, "deliver"), ("invalid-number", 0, "deliver"),
                                  ("stale-revision", 0, "deliver"), ("wrong-action", 0, "sign"),
                                  ("bad-field", 1, "deliver"), ("rejected", 1, "deliver"),
                                  ("delivered", 1, "deliver")):
        item = "initial-" + label
        outcome = "delivered" if label == "delivered" else "error"
        expected.append(("tool-start", item, ticket, action, "", ticket or None))
        expected.append(("tool-result", item, ticket, action, outcome, None))
    assert live == replayed == expected, (case, live, replayed, expected)
    print("Verified live and replayed delivery", case, replayed)


def cleanup(fixture):
    # launch() simulates a crash. The relay exits on stdin EOF, and Windows
    # holds its working directory until that process finishes shutting down.
    deadline = time.monotonic() + 8
    while True:
        try:
            fixture.cleanup()
            return
        except PermissionError as error:
            if getattr(error, "winerror", None) not in (5, 32) or time.monotonic() >= deadline:
                raise
            time.sleep(.1)


if __name__ == "__main__":
    agent, host, scratch = (Path(arg).resolve() for arg in sys.argv[1:4])
    scratch.mkdir(parents=True, exist_ok=True)
    cases = sys.argv[5:] or ["explicit", "bound"]
    fixture = tempfile.TemporaryDirectory(dir=scratch)
    try:
        root = Path(fixture.name)
        if any(case != "write" for case in cases):
            logic = root / "plugins/Logic"
            shutil.copytree(agent.parent / "Logic", logic, ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
            shutil.copy2(Path(sys.argv[4]).resolve(), logic / "View")
        for case in cases:
            assert case in ("explicit", "bound") or (case == "write" and os.name == "nt"), case
            check(agent, host, root / case, case)
    finally:
        cleanup(fixture)
