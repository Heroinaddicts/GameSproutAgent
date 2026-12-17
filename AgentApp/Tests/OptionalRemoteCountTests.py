"""Run a private Responses budget relay against isolated HTTP counting and inference fixtures."""
import argparse
from contextlib import contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from urllib.parse import urlsplit


MODEL = "optional-count-model"
THREAD = "optional-thread"
AGENT = "optional-component"


def encode(data):
    from BudgetRelayTests import policy_snapshot
    return json.dumps(policy_snapshot(data), ensure_ascii=False).encode("utf-8")


def record(path, data):
    with path.open("a", encoding="utf-8") as output:
        output.write(json.dumps(data, ensure_ascii=False) + "\n")


class Backend(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        server = self.server
        authorization = self.headers.get_all("Authorization", [])
        expected = ["Bearer " + server.api_key] if server.api_key else []
        if authorization != expected:
            status, reply = 401, {"error": {"type": "authentication_error", "message": "Fixture key mismatch"}}
        elif self.path == "/v1/responses/input_tokens":
            status, reply = server.count_status, server.count_body
        elif self.path == "/v1/responses":
            status, reply = server.response_status, server.response_body
        else:
            status, reply = 404, {"error": {"message": "Unknown fixture path"}}
        if callable(reply):
            reply = reply(body)
        entry = {"path": self.path, "body": body, "status": status, "response": reply,
                 "authorization_count": len(authorization), "auth_matches": authorization == expected}
        with server.record_lock:
            server.records.append(entry)
            record(server.log_path, entry)
        raw = encode(reply)
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)


@contextmanager
def upstream(root, name, count_status=200, count_body=None, response_status=200, response_body=None, api_key=""):
    root = Path(root)
    root.mkdir(parents=True, exist_ok=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Backend) as server:
        assert server.server_port not in (8081, 8082)
        server.url = f"http://127.0.0.1:{server.server_port}/v1"
        server.api_key = api_key
        server.count_status, server.response_status = count_status, response_status
        server.count_body = {"input_tokens": 277} if count_body is None else count_body
        server.response_body = {
            "id": "reply-" + name, "status": "completed",
            "output": [{"type": "message", "role": "assistant", "content": [{"type": "output_text", "text": name}]}],
            "usage": {"input_tokens": 331, "output_tokens": 17},
        } if response_body is None else response_body
        server.log_path = root / (name + "-upstream.jsonl")
        server.records = []
        server.record_lock = threading.Lock()
        worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.1})
        worker.start()
        try:
            yield server
        finally:
            server.shutdown()
            worker.join()


class Relay:
    def __init__(self, root, policy):
        self.root, self.policy = root, policy
        self.events = []
        self.condition = threading.Condition()
        self.eof = False

    def read_events(self, output):
        try:
            for line in output:
                event = json.loads(line)
                record(self.root / "events.jsonl", event if event.get("kind") != "ready" else
                       {key: value for key, value in event.items() if key != "endpoint"})
                with self.condition:
                    self.events.append(event)
                    self.condition.notify_all()
        finally:
            with self.condition:
                self.eof = True
                self.condition.notify_all()

    def wait_event(self, kind, *, after=0, **fields):
        def match():
            return next((row for row in self.events[after:] if row.get("kind") == kind and
                         all(row.get(key) == value for key, value in fields.items())), None)

        with self.condition:
            if not self.condition.wait_for(lambda: self.eof or match(), timeout=8) or not (row := match()):
                raise AssertionError(f"Missing {kind} event with {fields} in {self.root}")
            return row

    def request(self, payload):
        conn = http.client.HTTPConnection(self.endpoint.hostname, self.endpoint.port, timeout=12)
        try:
            conn.request("POST", self.endpoint.path + "/responses", encode(payload),
                         {"Content-Type": "application/json", "thread-id": THREAD})
            with conn.getresponse() as response:
                status, result = response.status, json.load(response)
            record(self.root / "client.jsonl", {"thread": THREAD, "body": payload, "status": status, "response": result})
            return status, result
        finally:
            conn.close()


@contextmanager
def relay(guard, root, peer, target=131072, window=131072, *, retry_limit=None):
    root = Path(root).resolve()
    policy = root / "profile" / "budget" / "sessions.json"
    policy.parent.mkdir(parents=True, exist_ok=True)
    project = "optional-project"
    project_sessions = {project: [
        {"id": "main", "name": "Project lead", "responsibility": "Coordinate", "relative_directories": []},
        {"id": AGENT, "name": "Component lead", "responsibility": "Check budgets", "relative_directories": []},
    ]}
    context = {"agent_id": AGENT, "agent_role": "component_lead", "project_id": project, "session_id": AGENT,
               "host_os": "fixture", "shell": "fixture", "cwd": str(root), "workspace_roots": [str(root)]}
    agents = {AGENT: {"thread": THREAD, "project": project, "role": "component_lead", "target": target,
                      "pinnedContext": context}}
    policy.write_bytes(encode({"version": 2, "agents": agents, "projectSessions": project_sessions}))
    env = {key: value for key, value in os.environ.items() if not key.startswith(("AGENTAPP_", "PYTHON"))}
    env.update(AGENTAPP_QWEN_BASE_URL=peer.url, AGENTAPP_RELAY_MODEL=MODEL, AGENTAPP_RELAY_CONTEXT_WINDOW=str(window),
               AGENTAPP_DATA_DIR=str(policy.parent.parent), PYTHONIOENCODING="utf-8", PYTHONDONTWRITEBYTECODE="1")
    if retry_limit is not None:
        env["AGENTAPP_RELAY_RETRY_LIMIT"] = str(retry_limit)
    client = Relay(root, policy)
    with (root / "guard.stderr").open("wb") as errors, subprocess.Popen(
            [sys.executable, "-B", "-u", str(Path(guard).resolve()), str(policy), "--parent-stdin"],
            cwd=root, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors) as proc:
        reader = threading.Thread(target=client.read_events, args=(proc.stdout,))
        reader.start()
        try:
            proc.stdin.write(encode({"auth_mode": "profile", "api_key": peer.api_key}) + b"\n")
            proc.stdin.flush()
            client.endpoint = urlsplit(client.wait_event("ready")["endpoint"])
            assert client.endpoint.hostname == "127.0.0.1" and client.endpoint.port not in (8081, 8082)
            yield client
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise AssertionError(f"Relay did not stop after EOF in {root}")
            finally:
                reader.join()
            assert proc.returncode == 0, (root, proc.returncode)


def check_core(guard, root):
    prompt = [{"role": "user", "content": "Which fixture processed this request?"}]
    missing = {"error": {"type": "not_found_error", "message": "Not Found"}}
    modes = {}
    for name, count_status, count_body in (
            ("exact", 200, {"input_tokens": 277}),
            ("missing", 404, missing)):
        case = root / name
        with upstream(case, name, count_status, count_body, api_key="fixture-only-" + name) as peer:
            with relay(guard, case, peer) as client:
                status, response = client.request({"model": MODEL, "input": prompt})
                assert status == 200, (name, status, response, case)
                assert response == peer.response_body, (name, response)
                assert [r["path"] for r in peer.records] == ["/v1/responses/input_tokens", "/v1/responses"], name
                counted, forwarded = peer.records
                assert counted["status"] == count_status and forwarded["status"] == 200
                assert counted["body"]["input"] == forwarded["body"]["input"] and prompt[0] in forwarded["body"]["input"]
                assert counted["body"]["model"] == forwarded["body"]["model"] == MODEL
                assert all(r["authorization_count"] == 1 and r["auth_matches"] for r in peer.records), name
                checked = client.wait_event("checked", agent=AGENT)
                assert checked["rejected"] is False and checked["effective"] == 131072
                assert checked["reserve"] == forwarded["body"]["max_output_tokens"] == 4096
                if count_status == 200:
                    assert checked["input"] == 277, checked
                else:
                    assert 0 < checked["input"] < checked["effective"] - checked["reserve"], checked
                modes[name] = checked.get("countMode")
                usage = client.wait_event("usage", requestId=checked["requestId"])
                assert usage["input"] == response["usage"]["input_tokens"] == 331
                assert usage["output"] == response["usage"]["output_tokens"] == 17
    assert modes == {"exact": "exact", "missing": "estimate"}, modes

    case = root / "inference-denied"
    denied = {"error": {"type": "billing_error", "code": "insufficient_credit", "message": "Fixture credit exhausted"}}
    with upstream(case, "denied", count_status=404, count_body=missing, response_status=402, response_body=denied,
                  api_key="fixture-only-denied") as peer, relay(guard, case, peer) as client:
        status, response = client.request({"model": MODEL, "input": prompt})
        assert (status, response) == (402, denied), (status, response)
        checked = client.wait_event("checked", countMode="estimate")
        assert checked["rejected"] is False and checked["effective"] == 131072, checked
    assert [(r["path"], r["status"]) for r in peer.records] == [("/v1/responses/input_tokens", 404),
                                                               ("/v1/responses", 402)], peer.records
    assert all(r["authorization_count"] == 1 and r["auth_matches"] for r in peer.records)
    assert not any(event["kind"] == "usage" for event in client.events), client.events


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guard", type=Path)
    parser.add_argument("scratch", type=Path)
    parser.add_argument("case", choices=("core", "budget", "failures"))
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix=args.case + "-", dir=args.scratch.resolve()))
    print(f"Optional count {args.case} evidence: {run_dir}", flush=True)
    if args.case == "core":
        check_core(args.guard.resolve(), run_dir)
    elif args.case == "budget":
        from OptionalCountBudgetChecks import check_budget
        check_budget(args.guard.resolve(), run_dir)
    else:
        from OptionalCountFailureChecks import check_failures
        check_failures(args.guard.resolve(), run_dir)
