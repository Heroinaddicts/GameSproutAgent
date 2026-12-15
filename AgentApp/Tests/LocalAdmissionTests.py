"""Exercise model admission with a controlled clock and a private loopback backend."""
import importlib.util
import json
import sys
import tempfile
import threading
from concurrent.futures import Future
from http.client import HTTPConnection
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
        self.server.models[label] = payload["model"]
        self.server.started[label].set()
        assert self.server.finish[label].wait(timeout=6)
        output = [{"type":"function_call", "name":"read_file", "call_id":"read-sample",
                   "arguments":'{"path":"example.txt"}'}] if label == "parent" else []
        self.json(200, {"status":"completed", "output":output, "usage":{"input_tokens":18000, "output_tokens":1}})


def guardian_and_waiter(relay, local, parallel, sibling_base=None, saved_profile=None, invalid=None):
    # Keep production route selection and both admission gates. All logical origins
    # use the same private backend, including the simulated Strata and Basalt routes.
    def connect(url, timeout=40):
        return HTTPConnection("127.0.0.1", backend.server_port, timeout=timeout)

    with tempfile.TemporaryDirectory() as folder, ThreadingHTTPServer(("127.0.0.1", 0), HoldingBackend) as backend, \
            ThreadingHTTPServer(("127.0.0.1", 0), relay.Handler) as server, patch.object(relay, "event"), \
            patch.object(relay, "connection", connect), patch.object(relay, "local_capacity", return_value=131072), \
            patch.object(relay.Counter, "count", return_value=200):
        labels = ["parent", "sibling", "g1", "g2", "followup", "revoked", "cross", "next", "repeat", "other",
                  "holding", "pending", "same"]
        backend.started = {label: threading.Event() for label in labels}
        backend.finish = {label: threading.Event() for label in labels}
        backend.models = {}
        server.route = "/private/v1"
        base = "http://127.0.0.1:8081/v1" if local else "https://primary.invalid/v1"
        routes = server.model_routes = relay.ModelRoutes(urlsplit(base), "local", 131072, "", None)
        routes.local_gate.tool_grace = 20
        gate = routes.local_gate if local else routes.project_gate
        server.policy = Path(folder) / "budget" / "sessions.json"
        server.policy.parent.mkdir()
        def registry(enabled):
            mode = "parallel" if enabled else "serial"
            execution = {"version":1, "mode":mode}
            if saved_profile:
                state = json.loads((saved_profile / f"{mode}.json").read_bytes())
                assert state["version"] == 2 and state["executionPolicy"] == execution, mode
                return state
            agents = {"a":{"thread":"parent", "project":"p", "target":0, "reviewerModel":"local", "reviewBinding":"first-turn"},
                      "guardian/a":{"target":0}, "b":{"thread":"sibling", "project":"p", "target":0},
                      "isolated":{"thread":"cross", "project":"q", "target":0}}
            members = {"p":[], "q":[]}
            for identity, row in agents.items():
                project = row.get("project", "p")
                reviewer = identity == "guardian/a"
                role = "guardian" if reviewer else "component_lead"
                if reviewer:
                    row.update(project=project, parentAgent="a")
                else:
                    members[project].append(dict(id=identity, name=identity, role="component", relative_directories=["."]))
                row.update(role=role, pinnedContext=dict(agent_facts(identity,project), agent_role=role,
                                                         session_id="a" if reviewer else identity))
            return {"version":2, "executionPolicy":execution, "agents":agents, "projectSessions":members}

        state = registry(parallel)
        agents = state["agents"]
        if invalid is not None:
            assert not parallel
            del state["executionPolicy"]
            state.update(invalid)
        if sibling_base:
            routes.replace({"op":"routes", "routes":{"route-b":{
                "base_url":sibling_base, "model":"alternate", "context_window":131072,
                "api_key":"", "max_output_tokens":0, "output_budget_tokens":0}}})
            agents["b"].update(modelProfileId="alternate", modelRoute="route-b")
        # A contrary project file must not override the registry, even when its policy is invalid.
        server.projects = Path(folder) / "projects.json"
        projects = [{"id":p, "name":p, "path":(Path(folder) / p).as_posix()} for p in ("p", "q")]
        def save_mode(enabled):
            server.projects.write_bytes(encode({"version":1, "activeProject":"p", "projects":projects,
                                                "executionMode":"serial" if enabled else "parallel"}))
            staged = server.policy.with_suffix(".tmp")
            staged.write_bytes(encode(state))
            staged.replace(server.policy)
        save_mode(parallel)
        for host in (backend, server):
            threading.Thread(target=host.serve_forever, args=(.05,), daemon=True).start()
        endpoint = urlsplit(f"http://127.0.0.1:{server.server_port}{server.route}")
        def submit(label, thread=None):
            thread = thread or label
            payload = {"model":"local", "input":label}
            if label == "parent":
                payload["tools"] = [{"type":"function","name":"read_file"}]
            headers = {}
            if label in ("g1", "g2", "revoked"):
                meta = {"x-codex-parent-thread-id":"parent", "x-openai-subagent":"guardian"}
                headers = {**meta, "session-id":"parent"}
                payload["client_metadata"] = {**meta, "thread_id":thread}
            return background(request, endpoint, payload, thread, headers)
        def started(label):
            assert backend.started[label].wait(timeout=3), (label, jobs[label].result() if jobs[label].done() else "queued")
            assert backend.models[label] == ("alternate" if label == "sibling" and sibling_base else "local")
        def finish(label):
            backend.finish[label].set()
            status, body = jobs[label].result(timeout=3)
            assert status == 200, (label,status,body)
            if label == "parent":
                assert body["output"][0]["call_id"] == "read-sample", body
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
            jobs["followup"] = submit("followup", "parent")
            started("followup")
            # The turn can close its review policy while another ephemeral reviewer is still queued.
            denied = submit("revoked")
            queued(gate, ["revoked"])
            if parallel:
                agents["a"]["reviewBinding"] = "another-turn"
            else:
                del agents["a"]["reviewerModel"]
            server.policy.write_bytes(encode(state))
            finish("followup")
            assert denied.result(timeout=3)[0] == 409 and not backend.started["revoked"].is_set()
            if not local and not sibling_base:
                # Switch in both directions on the same listener. A second request
                # from the same thread must still wait even when its peer can run.
                state = registry(not parallel)
                save_mode(not parallel)
                jobs["next"] = submit("next", "parent")
                started("next")
                jobs["repeat"] = submit("repeat", "parent")
                queued(gate, ["parent"])
                jobs["other"] = submit("other", "sibling")
                if parallel:  # Now serial.
                    queued(gate, ["parent", "sibling"])
                else:
                    started("other")
                    finish("other")
                finish("next")
                started("repeat")
                finish("repeat")
                if parallel:
                    started("other")
                    finish("other")
                    # Waiting in serial mode must not freeze a decision made at submission.
                    jobs["holding"] = submit("holding", "parent")
                    started("holding")
                    jobs["pending"] = submit("pending", "sibling")
                    queued(gate, ["sibling"])
                    state = registry(True)
                    save_mode(True)
                    started("pending")
                    jobs["same"] = submit("same", "parent")
                    queued(gate, ["parent"])
                    state = registry(False)
                    save_mode(False)
                    finish("holding")
                    # The same-family blocker has left. The other session still holds this project.
                    with gate.condition:
                        assert gate.condition.wait_for(
                            lambda: {t[0] for t in gate.active} == {"sibling"}, timeout=3)
                    queued(gate, ["parent"])
                    finish("pending")
                    started("same")
                    finish("same")
        finally:
            for event in backend.finish.values(): event.set()
            server.shutdown()
            backend.shutdown()


def policy_contract(relay, saved_profile=None):
    for enabled in (False, True):
        guardian_and_waiter(relay, local=False, parallel=enabled, saved_profile=saved_profile)
    for bad in ({}, {"executionPolicy":[]}, {"executionPolicy":{"version":2,"mode":"parallel"}},
                {"executionPolicy":{"version":True,"mode":"parallel"}}, {"executionPolicy":{"version":1,"mode":"other"}}):
        guardian_and_waiter(relay, local=False, parallel=False, saved_profile=saved_profile, invalid=bad)
    guardian_and_waiter(relay, local=True, parallel=True, sibling_base="http://127.0.0.1:8082/v1",
                        saved_profile=saved_profile)


if __name__ == "__main__":
    spec = importlib.util.spec_from_file_location("budget_guard", sys.argv[1])
    relay = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(relay)
    if len(sys.argv) > 2:
        policy_contract(relay, Path(sys.argv[2]))
        sys.exit(0)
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
    policy_contract(relay)
    guardian_and_waiter(relay, local=False, parallel=True, sibling_base="https://secondary.invalid/v1")
    guardian_and_waiter(relay, local=False, parallel=False, sibling_base="http://127.0.0.1:8082/v1")
    guardian_and_waiter(relay, local=False, parallel=True, sibling_base="http://127.0.0.1:8082/v1")
