"""Persisted native goals, automatic continuation and user-queue ordering on a read-only project."""
import json
import secrets
import threading

from NativeAppServerTests import MODEL, answer, call, check_queue, confirm, native, notification, thread_options
from NativeCollaboration import messages, output_text


class GoalPeer:
    model = MODEL

    def __init__(self):
        self.objective = "完成只读验收 " + secrets.token_hex(8)
        self.inputs = ["queued-goal-" + secrets.token_hex(6) for _ in range(2)]
        self.steps = iter(("initial", "first", "second", "continue", "stop-active-goal", "finish", "done"))
        self.seen = {key: threading.Event() for key in ("initial", "continue")}
        self.release = {key: threading.Event() for key in self.seen}

    def before_response(self, step):
        if step in self.seen:
            self.seen[step].set()
            assert self.release[step].wait(20), step

    def reply(self, request):
        phase = next(self.steps, None)
        assert phase is not None, "unexpected extra goal sampling"
        rows = request["input"]
        assert any(self.objective in part for role in ("user", "developer") for part in messages(rows, role))
        inputs = [s for s in messages(rows, "user") if s in self.inputs]
        assert inputs == self.inputs[:{"initial": 0, "first": 1}.get(phase, 2)], (phase, inputs)
        if phase == "finish":
            return phase, call("finish-goal", "update_goal", {"status": "complete"}, namespace="goals")
        if phase == "done":
            response, = [r for r in rows if r["type"] == "function_call_output" and r.get("call_id") == "finish-goal"]
            result = json.loads(output_text(response["output"]))
            assert result["goal"]["status"] == "complete" and result["goal"]["objective"] == self.objective
        return phase, answer("confirmed-" + phase)


def verify(exe, root, peer):
    home, work = root / "goal-home", root / "goal-work"
    home.mkdir()
    work.mkdir()
    options = thread_options(peer, work)
    demo = peer.exchange = GoalPeer()
    peer.received, peer.respond = threading.Event(), threading.Event()
    before = len(peer.steps)

    def get(server):
        return server.request("thread/goal/get", threadId=thread)["goal"]

    def set_status(server, status, **extra):
        mark = len(server.events)
        value = server.request("thread/goal/set", threadId=thread, origin="user", status=status, **extra)["goal"]
        assert value["threadId"] == thread and value["objective"] == demo.objective
        assert value["status"] == status and value["tokenBudget"] == 20000
        # Usage notifications for the preceding turn can arrive before this RPC's state change.
        def matches(event):
            return (event.get("method") == "thread/goal/updated" and event["params"]["threadId"] == thread
                    and event["params"]["goal"] == value)

        if not any(matches(event) for event in server.events[mark:]):
            server.until("confirmed goal state " + status, matches)
        return value

    try:
        with native(exe, home, peer) as server:
            thread = confirm(server.request("thread/start", **options, historyMode="paginated"), options)
            assert get(server) is None
            paused = set_status(server, "paused", objective=demo.objective, tokenBudget=20000)
            assert get(server) == paused
            assert len(peer.steps) == before
            mark = len(server.events)
            set_status(server, "active")
            active = notification(server, mark, "turn/started", thread)["turn"]
            assert demo.seen["initial"].wait(12), peer.steps
            entries = []
            for text in demo.inputs:
                row = server.request("thread/queue/add", threadId=thread, clientUserMessageId=text,
                                     input=[{"type": "text", "text": text}])["queuedSubmission"]
                assert row["clientUserMessageId"] == text and row["id"]
                entries.append(row)
            check_queue(server, thread, entries)
            demo.release["initial"].set()
            assert demo.seen["continue"].wait(15), peer.steps
            set_status(server, "paused")
            check_queue(server, thread, [])
            starts = [e["params"]["turn"]["id"] for e in server.events[mark:] if e.get("method") == "turn/started"]
            assert len(starts) == len(set(starts)) == 4 and starts[0] == active["id"]
            consumed = [(row["params"]["turnId"], row["params"]["item"]["clientId"]) for row in server.events[mark:]
                        if row.get("method") == "item/started" and row["params"]["item"]["type"] == "userMessage"]
            assert consumed == list(zip(starts[1:3], demo.inputs)), consumed
            tail = len(server.events)
            demo.release["continue"].set()
            notification(server, tail, "turn/completed", thread)
            turns = [e["params"]["turn"] for e in server.events[mark:] if e.get("method") == "turn/completed"]
            assert [t["id"] for t in turns] == starts and all(t["status"] == "completed" for t in turns)
            saved = get(server)
            assert saved["status"] == "paused" and saved["tokensUsed"] > 0
        assert peer.steps[before:] == ["initial", "first", "second", "continue"]
        with native(exe, home, peer) as cold:
            assert get(cold) == saved and thread not in cold.request("thread/loaded/list")["data"]
            assert confirm(cold.request("thread/resume", threadId=thread, excludeTurns=True, **options), options) == thread
            assert get(cold) == saved and len(peer.steps) == before + 4
            mark = len(cold.events)
            set_status(cold, "active")
            interrupted = notification(cold, mark, "turn/started", thread)["turn"]["id"]
            assert peer.received.wait(12)
            set_status(cold, "paused")
            cold.request("turn/interrupt", threadId=thread, turnId=interrupted)
            end = notification(cold, mark, "turn/completed", thread)["turn"]
            assert end["status"] == "interrupted" and end["id"] == interrupted
            peer.respond.set()
            stopped = get(cold)
            assert stopped["status"] == "paused"
            check_queue(cold, thread, [])
        with native(exe, home, peer) as cold:
            assert get(cold) == stopped and thread not in cold.request("thread/loaded/list")["data"]
            assert confirm(cold.request("thread/resume", threadId=thread, excludeTurns=True, **options), options) == thread
            assert get(cold) == stopped and len(peer.steps) == before + 5
            mark = len(cold.events)
            set_status(cold, "active")
            end = notification(cold, mark, "turn/completed", thread)["turn"]
            assert end["status"] == "completed" and end["id"] not in [*starts, interrupted]
            finished = get(cold)
            assert finished["status"] == "complete" and finished["objective"] == demo.objective
            assert finished["tokensUsed"] >= stopped["tokensUsed"]
            mark = len(cold.events)
            assert cold.request("thread/goal/clear", threadId=thread, origin="user") == {"cleared": True}
            notification(cold, mark, "thread/goal/cleared", thread)
            assert get(cold) is None
        with native(exe, home, peer) as cold:
            assert get(cold) is None and thread not in cold.request("thread/loaded/list")["data"]
        assert peer.steps[before:] == ["initial", "first", "second", "continue", "stop-active-goal", "finish", "done"]
        assert not list(work.iterdir())
    finally:
        for gate in demo.release.values():
            gate.set()
        peer.respond.set()
        del peer.exchange
