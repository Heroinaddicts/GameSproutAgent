"""Exercise the deployed Responses relay against an isolated counted HTTP backend."""
import http.client
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


def encode(value):
    return json.dumps(value, ensure_ascii=False).encode("utf-8")


def count(payload):
    # Deliberately simple and deterministic. The live fixture checks Strata's tokenizer.
    keys = ["instructions", "input", "tools", "tool_choice", "reasoning", "text"]
    return sum(len(encode(payload[k])) for k in keys if k in payload)


class Backend(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def json(self, code, content):
        body = encode(content)
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        state = self.server
        if self.path == "/v1/responses/input_tokens":
            state.counted.append(payload)
            self.json(200, {"input_tokens": count(payload)})
            return
        assert self.path == "/v1/responses"
        state.forwarded.append(payload)
        if not payload.get("stream"):
            self.json(200, {"usage": {"input_tokens": count(payload), "output_tokens": 1}})
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(b'data: {"type":"response.output_text.delta","delta":"first"}\n\n')
        self.wfile.flush()
        ready, _, _ = select.select([self.connection], [], [], 8)
        if ready:
            try:
                closed = self.connection.recv(1) == b""
            except ConnectionResetError:
                closed = True
            if closed:
                state.upstream_cancelled.set()


def request(endpoint, payload, thread="small", extra_headers=None):
    connection = http.client.HTTPConnection(endpoint.hostname, endpoint.port, timeout=5)
    connection.request("POST", endpoint.path + "/responses", encode(payload),
                       {"Content-Type": "application/json", "thread-id": thread, **(extra_headers or {})})
    response = connection.getresponse()
    try:
        return response.status, json.loads(response.read())
    finally:
        response.close()
        connection.close()


def check_stream_disconnect(endpoint, state, payload, reset):
    state.upstream_cancelled.clear()
    connection = http.client.HTTPConnection(endpoint.hostname, endpoint.port, timeout=5)
    try:
        connection.request("POST", endpoint.path + "/responses", encode({**payload, "stream": True}),
                           {"Content-Type": "application/json", "thread-id": "small"})
        # HTTP/1.0 transfers the connection's socket to HTTPResponse when headers arrive.
        with connection.sock.dup() as peer, connection.getresponse() as response:
            assert response.status == 200 and b'"delta":"first"' in response.readline()
            if reset:
                layout = "HH" if os.name == "nt" else "ii"
                peer.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack(layout, 1, 0))
            else:
                peer.shutdown(socket.SHUT_WR)
                assert state.upstream_cancelled.wait(3), "Downstream FIN left the upstream stream open"
    finally:
        connection.close()
    if reset:
        assert state.upstream_cancelled.wait(3), "Downstream RST left the upstream stream open"


def exercise(endpoint, state, policy_path):
    def set_policy(small, **reviewer):
        policy_path.write_bytes(encode({"version": 2, "agents": {
            "a": {"thread": "small", "target": small, **reviewer}, "b": {"thread": "large", "target": 131072},
            "guardian/a": {"target": 32768}}}))

    set_policy(8192)
    prompt = {"role": "user", "content": "Keep every word of this request."}
    call = {"type": "function_call", "call_id": "test-call", "name": "read_file", "arguments": "{}"}
    base = {"model": "local", "instructions": "Be concise.", "input": [prompt],
            "reasoning": {"effort": "none"}, "tools": [{"type": "function", "name": "read_file"}]}
    assert request(endpoint, base, "unknown")[0] != 200 and not state.forwarded
    parent = {"x-codex-parent-thread-id": "small", "x-openai-subagent": "guardian"}
    headers = {**parent, "session-id": "small"}
    review = {**base, "client_metadata": {**parent, "thread_id": "review-thread"}}
    assert request(endpoint, review, "review-thread", headers)[0] == 409  # Manual approval mode.
    set_policy(8192, reviewerModel="local")
    assert request(endpoint, {**review, "model": "other"}, "review-thread", headers)[0] == 409
    assert request(endpoint, review, "review-thread", {**headers, "session-id": "large"})[0] == 409
    assert request(endpoint, review, "review-thread", {**headers, "x-openai-subagent": "other"})[0] == 409
    assert request(endpoint, review, "review-thread", {})[0] == 409 and not state.forwarded
    assert request(endpoint, review, "review-thread", headers)[0] == 200
    assert state.forwarded[-1]["model"] == "local" and state.forwarded[-1]["max_output_tokens"] == 4096
    long_review = {**review, "input": [{"role": "user", "content": "approval evidence " * 800}]}
    assert count(long_review) > 8192 and request(endpoint, long_review, "review-thread", headers)[0] == 200
    assert request(endpoint, {**base, "input": long_review["input"]})[0] == 400
    set_policy(8192)
    assert request(endpoint, {**base, "max_output_tokens": 13})[0] == 200
    assert state.forwarded[-1]["max_output_tokens"] == 13 and state.counted[-1]["input"] == [prompt]

    tool_output = "prefix " + "project result " * 1300 + " suffix"
    result = {"type": "function_call_output", "call_id": "test-call", "output": tool_output}
    followup = {**base, "input": [prompt, call, result]}
    assert request(endpoint, followup)[0] == 200
    shortened = state.forwarded[-1]
    assert shortened["input"][:2] == [prompt, call] and shortened["input"][2]["call_id"] == "test-call"
    text = shortened["input"][2]["output"]
    assert len(text) < len(tool_output) and text.startswith("prefix ") and text.endswith(" suffix")
    assert count(shortened) + shortened["max_output_tokens"] + 8 <= 8192
    assert state.counted[-1]["input"] == shortened["input"]
    recent = [{"type": "function_call_output", "call_id": "recent-" + str(i), "output": "exact result " * 150}
              for i in range(2)]
    history = [prompt, call, result]
    for output in recent:
        history.extend([{**call, "call_id": output["call_id"]}, output])
    assert request(endpoint, {**base, "input": history})[0] == 200
    assert state.forwarded[-1]["input"][-4:] == history[-4:]
    assert request(endpoint, followup, "large")[0] == 200
    assert state.forwarded[-1]["input"] == followup["input"] and count(followup) + state.forwarded[-1]["max_output_tokens"] <= 131072

    huge = {**base, "input": [{"role": "user", "content": "hello " * 4000}]}
    accepted = len(state.forwarded)
    status, error = request(endpoint, huge)
    assert status == 400 and "预算" in error["error"]["message"] and len(state.forwarded) == accepted
    assert state.counted[-1]["input"] == huge["input"]
    set_policy(131072)
    assert request(endpoint, huge)[0] == 200 and state.forwarded[-1]["input"] == huge["input"]

    check_stream_disconnect(endpoint, state, base, reset=False)
    check_stream_disconnect(endpoint, state, base, reset=True)


def main():
    relay = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Backend) as backend:
        backend.counted, backend.forwarded, backend.upstream_cancelled = [], [], threading.Event()
        threading.Thread(target=backend.serve_forever, daemon=True).start()
        policy_path = Path(tmp) / "policy.json"
        policy_path.write_text('{"version":2,"agents":{}}')
        proc = subprocess.Popen([sys.executable, "-u", str(relay), str(policy_path)], stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, env={**os.environ, "AGENTAPP_QWEN_BASE_URL": f"http://127.0.0.1:{backend.server_port}/v1"})
        try:
            ready = json.loads(proc.stdout.readline())
            assert ready["kind"] == "ready"
            receipts = []
            def collect_receipts():
                for line in proc.stdout:
                    receipts.append(json.loads(line))
            reader = threading.Thread(target=collect_receipts, daemon=True)
            reader.start()
            exercise(urlsplit(ready["endpoint"]), backend, policy_path)
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=8)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
                backend.shutdown()
        reader.join(timeout=3)
        assert not reader.is_alive()
        guardian_checks = [r for r in receipts if r.get("agent") == "guardian/a" and r.get("kind") == "checked"]
        guardian_usage = [r for r in receipts if r.get("agent") == "guardian/a" and r.get("kind") == "usage"]
        assert len(guardian_checks) == len(guardian_usage) == 2
        assert all(r["effective"] == 32768 for r in guardian_checks)
        assert {r["requestId"] for r in guardian_checks} == {r["requestId"] for r in guardian_usage}
        assert any(r.get("agent") == "a" and r.get("effective") == 8192 and r.get("rejected") for r in receipts)


if __name__ == "__main__":
    main()
