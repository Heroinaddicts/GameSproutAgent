"""A visible, idle session asks for an earlier page during a detached native probe."""
import json
import os
from pathlib import Path
import shutil
import sys
import threading
import time
import uuid

from CheckMissingRolloutRecovery import THREAD
from CheckQueuedDispatchRecovery import drive, events, read, seed, server, write
from NativeHistoryFixture import NativeHistory, PAGES
from TestPluginFixture import temporary_plugins


def serve(root, label):
    history = NativeHistory(root)
    history.turns[THREAD] = read(root / (THREAD + ".older.json")) + [read(root / (THREAD + ".json"))]
    pending = None

    def fence(send):
        while not (root / (label + "-requested")).exists():
            time.sleep(.01)
        # A scoped RPC drains all requests issued synchronously by LoadEarlierTurns.
        send({"id":"page-fence", "method":"fixture/barrier", "params":{"threadId":THREAD}})

    def handle(request, send):
        nonlocal pending
        method = request.get("method")
        if request["id"] == "page-fence":
            assert pending and request["error"]["code"] == -32601
            (root / (label + "-drained")).touch()
            if label == "disconnect":
                raise SystemExit(0)  # Close the real stdio peer with the probe still outstanding.
            send(pending)
            pending = None
            return None
        if method in ("turn/start", "thread/queue/start", "thread/queue/add"):
            write(root / "unexpected-start.json", {"method":method})
            (root / (label + "-settled")).touch()
            return None
        if method not in (*PAGES, "thread/read"):
            return request
        params = request["params"]
        assert params["threadId"] == THREAD
        if pending:
            write(root / "overlap.json", {"held":PAGES[0], "method":method, "earlier":bool(params.get("cursor"))})
            (root / (label + "-settled")).touch()
            return None
        if method == "thread/read":
            assert params["includeTurns"] is False
            result = {"thread":{"id":THREAD, "status":{"type":"idle"}, "turns":[]}}
        else:
            result, _ = history.page(method, params, turn_limit=1)
        reply = {"id":request["id"], "result":result}
        if (method == PAGES[0] and not params.get("cursor") and (root / (label + "-recheck")).exists()
                and not (root / (label + "-held")).exists()):
            pending = reply
            (root / (label + "-held")).touch()
            threading.Thread(target=fence, args=(send,), daemon=True).start()
        else:
            send(reply)
        return None

    server(root, interleave=handle)


def check(agent, host, root, plugins, label):
    print(f"Earlier page during recovery ({label}): {root}", flush=True)
    seed(root)
    profile = root / "profile"
    for number in (1, 2):
        (profile / f"collaborations/{number}.json").unlink()
    sessions = profile / "sessions.json"
    data = read(sessions)
    main, = [s for s in data["sessions"] if s["id"] == data["selected"]["p"]]
    main["threadId"] = THREAD
    data["sessions"] = [main]
    write(sessions, data)
    journal = profile / "project-execution.json"
    row = dict(project="p", owner=main["id"], actor=main["id"], thread=THREAD, turn="unresolved", ephemeral=False)
    write(journal, dict(version=1, submitted=[row]))
    def turn(key, text):
        return dict(id=key, status="completed", items=[dict(type="agentMessage", id="item-" + key, text=text)])
    write(root / (THREAD + ".json"), turn("current", "recent text"))
    write(root / (THREAD + ".older.json"), [turn("older", "older text")])

    drive(agent, host, root, label, "settled", plugins=plugins, script=__file__)
    assert not (root / "overlap.json").exists(), read(root / "overlap.json")
    assert not (root / "unexpected-start.json").exists()
    assert not (root / (label + "-duplicate")).exists()
    assert all((root / (label + "-" + name)).exists()
               for name in ("recheck","held","requested","drained","callback"))
    assert read(journal)["submitted"] == [row]
    assert events(root).count(["thread/resume", THREAD]) == 1
    pages = [json.loads(line) for line in (root / "page-requests.jsonl").read_bytes().splitlines()]
    # Initial resume reconciles old headers only. User paging is the only
    # operation allowed to read the older body, and only after the fence.
    assert [(r["turn"], r["offset"]) for r in pages if r["method"] == PAGES[1]] == (
        [("current", 0)] if label == "disconnect" else [("current", 0), ("older", 0)]), pages
    assert [r["offset"] for r in pages if r["method"] == PAGES[0]][:3] == [0, 1, 0], pages
    print(f"Verified {label}: one page completion, unresolved slot preserved, no submission", flush=True)


if __name__ == "__main__":
    if "AGENT_QUEUE_FIXTURE_SERVER" in os.environ:
        serve(Path(os.environ["AGENT_QUEUE_FIXTURE_SERVER"]), os.environ["AGENT_QUEUE_FIXTURE_PASS"])
    else:
        agent, host, scratch, driver = (Path(p).resolve() for p in sys.argv[1:5])
        os.environ["AGENTAPP_PYTHON"] = sys.executable
        root = scratch / uuid.uuid4().hex[:12]
        plugins = temporary_plugins(root)
        shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module",
                        ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
        (plugins / "Logic/View").mkdir()
        shutil.copy2(driver, plugins / "Logic/View")
        for label in sys.argv[5:] or ("resume", "disconnect"):
            assert label in ("resume", "disconnect")
            check(agent, host, root / label, plugins, label)
