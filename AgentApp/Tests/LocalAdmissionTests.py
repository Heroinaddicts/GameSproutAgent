"""Exercise single-slot admission with a controlled clock and a private loopback backend."""
import importlib.util
import json
import sys
import tempfile
import threading
from concurrent.futures import Future
from http.server import ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
from urllib.parse import urlsplit

from BudgetRelayTests import Backend, agent_facts, encode, request


def background(operation, *args):
    result = Future()
    def run():
        try:
            result.set_result(operation(*args))
        except Exception as error:
            result.set_exception(error)
    threading.Thread(target=run, daemon=True).start()
    return result


def queued(gate, names):
    with gate.condition:
        assert gate.condition.wait_for(lambda: [w[0] for w in gate.waiters] == names, timeout=3), names


def never_cancel():
    return False


def bounded_batches(relay, limited_by_time):
    now = [0.]
    gate = relay.LocalAdmission(max_requests=8 if limited_by_time else 2, max_seconds=12, tool_grace=2)
    with patch.object(relay, "time", SimpleNamespace(monotonic=lambda: now[0])):
        first = gate.enter("long", never_cancel)
        other = background(gate.enter, "other", never_cancel)
        queued(gate, ["other"])
        same = background(gate.enter, "long", never_cancel)
        queued(gate, ["other", "long"])
        now[0] = 180.  # A cold prefill takes longer than a full time slice.
        gate.leave(first, True)
        second = same.result(timeout=3)
        assert not other.done()
        third = background(gate.enter, "long", never_cancel)
        queued(gate, ["other", "long"])
        now[0] += 13. if limited_by_time else .1
        gate.leave(second, True)
        rotated = other.result(timeout=3)
        assert not third.done()
        gate.leave(rotated, False)
        gate.leave(third.result(timeout=3), False)


def grace_and_disconnect(relay):
    now = [0.]
    gone = threading.Event()
    gate = relay.LocalAdmission(tool_grace=1.5)
    with patch.object(relay, "time", SimpleNamespace(monotonic=lambda: now[0])):
        first = gate.enter("long", never_cancel)
        abandoned = background(gate.enter, "gone", gone.is_set)
        queued(gate, ["gone"])
        next_up = background(gate.enter, "waiting", never_cancel)
        queued(gate, ["gone", "waiting"])
        gone.set()
        assert abandoned.result(timeout=3) is None
        queued(gate, ["waiting"])
        gate.leave(first, True)
        with gate.condition:
            assert not next_up.done()
            now[0] = 1.6  # The active tool did not produce a follow-up inside its grace period.
            gate.condition.notify_all()
        gate.leave(next_up.result(timeout=3), False)


class HoldingBackend(Backend):
    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        label = payload["input"][-1]["content"]
        self.server.started[label].set()
        assert self.server.finish[label].wait(timeout=6)
        output = [{"type":"function_call", "name":"example"}] if label == "parent" else []
        self.json(200, {"status":"completed", "output":output, "usage":{"input_tokens":18000, "output_tokens":1}})


def guardian_and_waiter(relay, local, parallel):
    gate = relay.LocalAdmission(tool_grace=20) if local else relay.RemoteAdmission()
    with tempfile.TemporaryDirectory() as folder, ThreadingHTTPServer(("127.0.0.1", 0), HoldingBackend) as backend, \
            ThreadingHTTPServer(("127.0.0.1", 0), relay.Handler) as server, patch.object(relay, "event"):
        labels = ["parent", "sibling", "g1", "g2", "followup", "revoked", "cross"]
        backend.started = {label: threading.Event() for label in labels}
        backend.finish = {label: threading.Event() for label in labels}
        server.route, server.admission = "/private/v1", gate
        server.upstream = urlsplit(f"http://127.0.0.1:{backend.server_port}/v1")
        # Count in memory so only actual generations occupy the held backend.
        server.counter = SimpleNamespace(local=False, deepseek=False, count=lambda body, auth: len(encode(body)))
        server.policy = Path(folder) / "policy.json"
        agents = {"a":{"thread":"parent", "project":"p", "target":0, "reviewerModel":"local", "reviewBinding":"first-turn"},
                  "guardian/a":{"target":0}, "b":{"thread":"sibling", "project":"p", "target":0},
                  "isolated":{"thread":"cross", "project":"q", "target":0}}
        for identity, row in agents.items():
            row["pinnedContext"] = agent_facts(identity, row.get("project", "p"))
        server.policy.write_bytes(encode({"agents":agents}))
        server.projects = Path(folder) / "projects.json"
        server.projects.write_bytes(encode({"projects":[{"id":"p","collaborationMode":"parallel" if parallel else "serial"}]}))
        for host in (backend, server):
            threading.Thread(target=host.serve_forever, args=(.05,), daemon=True).start()
        endpoint = urlsplit(f"http://127.0.0.1:{server.server_port}{server.route}")
        def submit(label):
            thread = "parent" if label == "followup" else label
            payload = {"model":"local", "input":label}
            headers = {}
            if label in ("g1", "g2", "revoked"):
                meta = {"x-codex-parent-thread-id":"parent", "x-openai-subagent":"guardian"}
                headers = {**meta, "session-id":"parent"}
                payload["client_metadata"] = {**meta, "thread_id":thread}
            return background(request, endpoint, payload, thread, headers)
        def started(label):
            assert backend.started[label].wait(timeout=3), label
        def finish(label):
            backend.finish[label].set()
            assert jobs[label].result(timeout=3)[0] == 200, label
        jobs = {}
        try:
            jobs["parent"] = submit("parent")
            started("parent")
            if not local:
                jobs["cross"] = submit("cross")
                started("cross")
                finish("cross")
            jobs["sibling"] = submit("sibling")
            pending = []
            if parallel and not local:
                started("sibling")
            else:
                pending.append("sibling")
                queued(gate, pending)
            for label in ("g1", "g2"):
                jobs[label] = submit(label)
                pending.append(label)
                queued(gate, pending)
            assert not any(backend.started[g].is_set() for g in ("g1","g2"))
            finish("parent")
            if local:
                # The first review breaks warm tool affinity. A second review cannot starve an ordinary waiter.
                order = ("g1", "sibling", "g2")
            elif parallel:
                finish("sibling")
                order = ("g1", "g2")
            else:
                order = ("sibling", "g1", "g2")
            for i, label in enumerate(order):
                started(label)
                assert not any(backend.started[later].is_set() for later in order[i + 1:])
                finish(label)
            jobs["followup"] = submit("followup")
            started("followup")
            # The turn can close its review policy while another ephemeral reviewer is still queued.
            denied = submit("revoked")
            queued(gate, ["revoked"])
            if parallel:
                agents["a"]["reviewBinding"] = "another-turn"
            else:
                del agents["a"]["reviewerModel"]
            server.policy.write_bytes(encode({"agents":agents}))
            finish("followup")
            assert denied.result(timeout=3)[0] == 409 and not backend.started["revoked"].is_set()
        finally:
            for event in backend.finish.values(): event.set()
            server.shutdown()
            backend.shutdown()


if __name__ == "__main__":
    spec = importlib.util.spec_from_file_location("budget_guard", sys.argv[1])
    relay = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(relay)
    for inputs in ([], [{"type": "function_call_output", "call_id": "unbound", "output": "result"}]):
        try:
            relay.pin_agent_context({"input": inputs}, agent_facts("a", "p"), local=True)
        except ValueError as exc:
            assert "用户任务历史" in str(exc)
        else:
            raise AssertionError("Runtime facts became a new user task")
    bounded_batches(relay, limited_by_time=False)
    bounded_batches(relay, limited_by_time=True)
    grace_and_disconnect(relay)
    guardian_and_waiter(relay, local=True, parallel=False)
    guardian_and_waiter(relay, local=False, parallel=False)
    guardian_and_waiter(relay, local=False, parallel=True)
