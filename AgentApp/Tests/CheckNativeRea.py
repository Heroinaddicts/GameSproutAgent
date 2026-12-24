"""Paired kernel. Real MCP access with all four engineering skills disabled."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import hashlib
import json
from pathlib import Path
import queue
import tempfile
import threading

from DesktopFixture import REA_TOOLS, arguments, run
from NativeAppServerTests import answer, call, encode
from NativeCollaboration import delivery, messages
from ReaInspection import configure_runtime

QUESTION = "check-released-units"
CHILDREN = {"full": "all", "fresh": "none"}
VALUES = ["ROOT_PUBLISHED", "FIRST_PUBLISHED", "SECOND_PUBLISHED", "THIRD_PUBLISHED"]
SOURCE = ("\n".join(VALUES) + "\n").encode()
DIGEST = hashlib.sha256(SOURCE).hexdigest()


def visible(result):
    if isinstance(result, str):
        return result
    assert isinstance(result, list) and result
    assert all(part["type"] == "input_text" for part in result)
    return "\n".join(part["text"] for part in result)


def inspect(key, index):
    args = dict(view="strings", path="unit.txt", query=VALUES[index])
    return call(key, "rea_inspect", args, namespace="mcp__rea")


def confirm_output(rows, key, index):
    match, = [row for row in rows if row["type"] == "function_call_output" and row["call_id"] == key]
    body = visible(match["output"])
    assert "REA_BUSY" not in body and "ISOLATED_OTHER" not in body
    # The kernel prefixes MCP text with timing. Check the returned page itself.
    result = json.loads(body[body.index("{"):])
    assert result.get("ok") is True and result.get("engine") == "REA" and result.get("view") == "strings", key
    assert result.get("sha256") == DIGEST and result.get("path") == "unit.txt", key
    assert result["items"] == [VALUES[index]], key


class Exercise:
    def __init__(self):
        self.steps, self.threads = [], {}

    def replay(self, req):
        rows = req["input"]
        assert req["model"] == "gpt-5.5" and req["stream"]
        assert not any(key in json.dumps(req) for key in ("AGENTAPP_REA_PIPE", "AGENTAPP_REA_GRANT",
                   "ISOLATED_OTHER", "<name>dotnet-engineering</name>", "mcp__fixture"))
        group, = [tool for tool in req["tools"] if tool.get("name") == "mcp__rea"]
        assert group["type"] == "namespace" and sorted(t["name"] for t in group["tools"]) == sorted(REA_TOOLS)
        assert not any(tool.get("name") == "rea_inspect" for tool in req["tools"])
        metadata = req["client_metadata"]
        present = [name for name in CHILDREN if delivery(
            rows, False, "NEW_TASK", "/root", "/root/" + name, "sample-" + name)]
        role = present[0] if present else "root"
        assert len(present) <= 1 and (QUESTION in messages(rows, "user")) == (role != "fresh")
        identity = (metadata["thread_id"], metadata["turn_id"])
        assert self.threads.setdefault(role, identity) == identity
        outputs = [row["call_id"] for row in rows if row["type"] == "function_call_output"]
        assert len(set(outputs)) == len(outputs)
        if present:
            key = "inspect-" + role
            index = 1 if role == "full" else 2
            if key not in outputs:
                return key, [inspect(key, index)]
            confirm_output(rows, key, index)
            return "answer-" + role, [answer("confirmed-" + role)]
        if not outputs:
            return "four", [inspect("root-" + str(i), i) for i in range(4)]
        for i in range(4):
            confirm_output(rows, "root-" + str(i), i)
        if "deny" not in outputs:
            return "deny", [call("deny", "rea_inspect", {"view": "strings", "path": "../other/unit.txt"},
                                 namespace="mcp__rea")]
        denied, = [row for row in rows if row["type"] == "function_call_output" and row["call_id"] == "deny"]
        assert "OUT_OF_SCOPE" in visible(denied["output"]), "missing typed refusal"
        for name, mode in CHILDREN.items():
            key = "spawn-" + name
            if key not in outputs:
                return key, [call(key, "spawn_agent", dict(task_name=name, message="sample-" + name,
                     fork_turns=mode), namespace="collaboration", encrypted_function_args=[])]
        received = [delivery(rows, False, "FINAL_ANSWER", "/root/" + name, "/root",
                             "confirmed-" + name) for name in CHILDREN]
        if received == [1, 1]:
            return "terminal", [answer("all-receipts-verified")]
        assert max(received) <= 1
        count = sum(key.startswith("wait-") for key in outputs)
        assert count < 3, "incomplete child replies"
        key = "wait-" + str(count)
        return key, [call(key, "wait_agent", dict(timeout_ms=25000), namespace="collaboration")]


class Local(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        try:
            data = self.rfile.read(int(self.headers["Content-Length"]))
            if self.path == "/v1/responses/input_tokens":
                return self.send(encode({"input_tokens": 500}), "application/json")
            assert self.path == "/v1/responses"
            case = self.server.case
            with self.server.lock:
                step, items = case.replay(json.loads(data))
                assert step not in case.steps, "replayed request"
                case.steps.append(step)
                print("Native MCP", step, flush=True)
            identity = "resp_" + step
            frames = [dict(type="response.created", response=dict(id=identity))]
            for pos, item in enumerate(items):
                frames.append(dict(type="response.output_item.done", output_index=pos, item=item))
            frames.append(dict(type="response.completed", response=dict(id=identity, status="completed",
                               output=items, usage=dict(input_tokens=500, output_tokens=20, total_tokens=520))))
            self.send(b"".join(b"data: " + encode(frame) + b"\n\n" for frame in frames), "text/event-stream")
        except Exception as exc:
            self.server.failures.put(exc)
            self.send_error(400)

    def send(self, data, mime):
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Content-Type", mime)
        self.end_headers()
        self.wfile.write(data)


def check(args, root, peer):
    env = {}
    configure_runtime(root, env, "official", args.agent)
    for folder in ("project", "other", "profile"):
        (root / folder).mkdir()
    local, outside = root / "project/unit.txt", root / "other/unit.txt"
    local.write_bytes(SOURCE)
    outside.write_bytes(b"ISOLATED_OTHER")
    model = dict(id="fixture", name="Fixture", baseUrl=f"http://127.0.0.1:{peer.server_port}/v1",
                 model="gpt-5.5", contextWindow=131072)
    (root / "profile/model-services.json").write_bytes(encode(dict(version=2, defaultId="fixture", profiles=[model])))
    case = peer.case
    run(args, root, env=env, timeout=115)
    steps = list(case.steps)
    assert steps[0:2] == ["four", "deny"] and steps[-1] == "terminal"
    assert set(case.threads) == {"root", *CHILDREN}
    assert len({tid for tid, turn in case.threads.values()}) == 3
    assert case.threads["root"][0] == (root / "first-thread").read_text(encoding="utf-8")
    run(args, root, env=env, timeout=115)
    assert case.steps == steps, "restoration replayed an old turn"
    assert local.read_bytes() == SOURCE and outside.read_bytes() == b"ISOLATED_OTHER"
    assert not list((root / "profile").glob("rea-*"))
    print("Native cold resume, fork, switch, four calls and both child inheritance modes verified", flush=True)


if __name__ == "__main__":
    args = arguments()
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="native-") as tmp, \
            ThreadingHTTPServer(("127.0.0.1", 0), Local) as server:
        server.daemon_threads = False
        server.failures, server.case, server.lock = queue.Queue(), Exercise(), threading.Lock()
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            check(args, Path(tmp), server)
        finally:
            server.shutdown()
            worker.join()
            server.server_close()
            if not server.failures.empty():
                raise server.failures.get()
