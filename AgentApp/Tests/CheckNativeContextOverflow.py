"""Exercise native Codex compaction through budget_guard and a loopback Responses fixture."""
import argparse
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import subprocess
import tempfile
import threading
import time

from OptionalRemoteCountTests import AGENT, MODEL, encode, relay


LARGE, SMALL = 131072, 8192
FULL = 1048576
BLOCK = "native-history-block"
CURRENT = "native-current-question"
SUMMARY = "native-summary"
SINGLE = "native-oversize-input"


class Responses(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, data, mime="application/json"):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        peer = self.server
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        items = body["input"]
        text = json.dumps(items)
        # Synthetic usage keeps the sample small. Three 3300-token replies force
        # native pre-turn compaction when the same thread resumes at 8192.
        size = 9500 if peer.exhausted or SINGLE in text else 300 + text.count(BLOCK) * 3300
        if peer.synthetic_input is not None:
            size = peer.synthetic_input
        if self.path == "/v1/responses/input_tokens":
            peer.counted.append((len(items), size))
            if len(peer.counted) > 20:
                return self.send_error(400, "native retry bound exceeded")
            return self.reply(encode({"input_tokens": size}))
        if self.path != "/v1/responses":
            return self.send_error(404)
        peer.forwarded.append(text)
        peer.synthetic_input = None
        peer.responses += 1
        index = peer.responses
        answer = "done" if CURRENT in text else SUMMARY
        if peer.seeding:
            answer = BLOCK
        output = 3300 if peer.seeding else 5
        usage = {"input_tokens": size, "output_tokens": output, "total_tokens": size + output}
        item = {"type": "message", "role": "assistant", "id": f"msg_{index}", "status": "completed",
                "content": [{"type": "output_text", "text": answer}]}
        events = [
            {"type": "response.created", "response": {"id": f"resp_{index}"}},
            {"type": "response.output_item.done", "item": item},
            {"type": "response.completed", "response": {"id": f"resp_{index}", "status": "completed",
                                                       "output": [item], "usage": usage}},
        ]
        self.reply(b"".join(b"data: " + encode(event) + b"\n\n" for event in events), "text/event-stream")


@contextmanager
def native(exe, root, client, window, thread=None, *, receipt_host=None, notifications=None,
           dynamic_tools=(), on_tool=None, prior_items=()):
    home, work, staging = root / "codex", root / "work", root / "tmp"
    for directory in (home, work, staging):
        directory.mkdir(exist_ok=True)
    # No inherited auth, MCP configuration, plugins or user rollout directory.
    env = {k: v for k, v in os.environ.items() if k.upper() in {
        "PATH", "PATHEXT", "SYSTEMROOT", "SYSTEMDRIVE", "WINDIR", "COMSPEC", "PROGRAMFILES",
        "PROGRAMFILES(X86)", "PROGRAMW6432", "PROCESSOR_ARCHITECTURE", "NUMBER_OF_PROCESSORS", "OS"}}
    env.update(CODEX_HOME=str(home), USERPROFILE=str(root), HOME=str(root), APPDATA=str(root),
               LOCALAPPDATA=str(root), TEMP=str(staging), TMP=str(staging), TMPDIR=str(staging),
               GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, NO_PROXY="127.0.0.1,localhost",
               HTTP_PROXY="http://127.0.0.1:9", HTTPS_PROXY="http://127.0.0.1:9", ALL_PROXY="http://127.0.0.1:9")
    if receipt_host:
        assert receipt_host == root / "powershell.exe" and receipt_host.is_file()
        env["CODEX_POWERSHELL_PATH"] = str(receipt_host)
    provider = ('model_providers.gamesprout={name="AgentApp",wire_api="responses",supports_websockets=false,request_max_retries=0,stream_max_retries=0,'
                f'base_url="{client.endpoint.geturl()}"}}')
    args = [exe, "-c", 'model_provider="gamesprout"', "-c", provider, "-c", "features.plugins=false", "-c", "features.unbounded_connection_retries=false",
            "-c", "analytics.enabled=false", "-c", "check_for_update_on_startup=false",
            "-c", "skills.bundled.enabled=false", "app-server", "--listen", "stdio://"]
    with (root / "codex.stderr").open("ab") as errors, subprocess.Popen(
            args, env=env, cwd=home, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as proc:
        inbox = queue.Queue()

        def read():
            for line in proc.stdout:
                inbox.put(json.loads(line))
            inbox.put(None)

        reader = threading.Thread(target=read, daemon=True)
        reader.start()

        def send(message):
            proc.stdin.write(encode(message) + b"\n")
            proc.stdin.flush()

        def receive(deadline):
            try:
                message = inbox.get(timeout=max(.01, deadline - time.monotonic()))
            except queue.Empty:
                raise AssertionError("Codex did not respond within 15 seconds") from None
            assert message and time.monotonic() < deadline, "Codex closed or exceeded the response deadline"
            return message

        def request(number, method, params):
            send({"id": number, "method": method, "params": params})
            deadline = time.monotonic() + 15
            while (message := receive(deadline)).get("id") != number:
                pass
            assert "result" in message, message
            return message["result"]

        def turn(prompt=None, number=3, *, dispatch=None):
            assert (prompt is None) != (dispatch is None)
            params = {"threadId": active, "input": []}
            if dispatch is None:
                params["input"].append({"type": "text", "text": prompt})
            else:
                params["turnTrigger"] = "gamesprout_collaboration_event"
                params["toolOutput"] = dict(name=params["turnTrigger"], output=json.dumps(dispatch))
            result = request(number, "turn/start", params)
            deadline = time.monotonic() + 15
            compacted, errors, windows = False, [], []
            while True:
                message = receive(deadline)
                method, params = message.get("method"), message.get("params", {})
                if notifications is not None:
                    notifications.append((method,params))
                if method == "item/tool/call":
                    assert on_tool is not None and params["threadId"] == active and params["turnId"] == result["turn"]["id"]
                    success, output = on_tool(params)
                    assert type(success) is bool
                    send({"id": message["id"], "result": {"success": success, "contentItems": [
                        {"type": "inputText", "text": json.dumps(output)}]}})
                    continue
                if method == "error":
                    errors.append(params["willRetry"])
                if method == "thread/tokenUsage/updated" and params["threadId"] == active:
                    windows.append(params["tokenUsage"].get("modelContextWindow"))
                if method == "item/completed" and params["item"]["type"] == "contextCompaction":
                    compacted = True
                if method == "turn/completed":
                    completed = params["turn"]
                    assert completed["id"] == result["turn"]["id"] and params["threadId"] == active
                    if completed["status"] == "completed" and window == FULL:
                        assert windows and windows[-1] == FULL * 95 // 100, windows
                    return completed, compacted, errors

        try:
            info = request(1, "initialize", {"clientInfo": {"name": "gamesprout_agent", "version": "0.1"},
                                            "capabilities": {"experimentalApi": True, "requiredHumanApproval": True}})
            assert Path(info["codexHome"]).samefile(home)
            send({"method": "initialized"})
            config = {"features.shell_tool": False, "agents.enabled": False, "web_search": "disabled",
                      "model_context_window": window, "model_auto_compact_token_limit": window * 9 // 10,
                      "model_reasoning_effort": "none", "features.tool_search": False}
            if prior_items:
                # Only the archival control needs lossless tool history. One
                # token per input byte is a conservative bound, including UTF-8.
                config["tool_output_token_limit"] = max(len(item["output"].encode()) for item in prior_items
                                                        if item["type"] == "function_call_output")
            # Native provider resolution must honor the requested window without a generated catalog.
            assert "model_catalog_json" not in config
            params = {"model": MODEL, "modelProvider": "gamesprout", "cwd": str(work),
                      "runtimeWorkspaceRoots": [str(work)], "approvalPolicy": "never",
                      "sandbox": "read-only", "config": config}
            if dynamic_tools:
                assert not thread and on_tool is not None
                params["dynamicTools"] = list(dynamic_tools)
            if receipt_host:
                shell = request(10, "environment/info", {"environmentId":"local"})["shell"]
                if shell["name"] != "powershell" or not Path(shell["path"]).samefile(receipt_host):
                    raise RuntimeError("The native kernel did not select the offline receipt fixture")
                config.update({"features.shell_tool":True, "features.unified_exec":True,
                               "features.unified_exec_tty":False, "allow_login_shell":False,
                               "tools.update_plan.enabled":True})
                params["sandbox"] = "danger-full-access"
            if thread:
                params.update(threadId=thread, excludeTurns=True)
            opened = request(2, "thread/resume" if thread else "thread/start", params)
            active = opened["thread"]["id"]
            assert opened["modelProvider"] == "gamesprout" and (not thread or thread == active)
            if thread:
                assert opened["thread"]["turns"] == []
            if prior_items:
                # Load only closed response pairs on an idle, isolated thread.
                # No turn is started and none of the historical tools is executed.
                injected = request(11, "thread/inject_items", {"threadId":active, "items":list(prior_items)})
                assert injected == {}
            registry = json.loads(client.policy.read_bytes())
            entry = registry["agents"][AGENT]
            entry.update(thread=active, target=window,
                         budgetPolicy=dict(entry["budgetPolicy"],window=window,reserve=min(4096,window//4)))
            entry["pinnedContext"].update(cwd=str(work), workspace_roots=[str(work)], sandbox="read-only")
            client.policy.write_bytes(encode(registry))
            yield active, turn, info["userAgent"]
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
            reader.join(timeout=2)
            assert proc.returncode == 0 and not reader.is_alive()


def check_long_window(exe, guard, root, peer):
    peer.counted, peer.forwarded = [], []
    peer.seeding, peer.exhausted = False, False
    with relay(guard, root, peer, target=FULL, window=FULL) as client:
        with native(exe, root, client, FULL) as (thread, turn, version):
            peer.synthetic_input = 310000  # Above the old native fallback, below the configured limit.
            completed, compacted, errors = turn("long-history")
            assert completed["status"] == "completed" and not compacted and not errors, completed
        with native(exe, root, client, FULL, thread) as (_, turn, _):
            completed, compacted, errors = turn("resume-without-premature-compaction")
            assert completed["status"] == "completed" and not compacted and not errors, completed
            assert len(peer.forwarded) == 2, len(peer.forwarded)
            # Cross 90% of the raw window, but stay below 95% usable. Native
            # Codex compacts before the next turn or at the previous turn end.
            peer.synthetic_input = FULL * 9 // 10 + 100
            completed, early, errors = turn("reach-compact-threshold", 4)
            assert completed["status"] == "completed" and not errors, completed
            completed, late, errors = turn(CURRENT, 5)
            assert completed["status"] == "completed" and not errors and (early or late), completed
            assert len(peer.forwarded) == 5 and CURRENT in peer.forwarded[-1], len(peer.forwarded)
    print("PASS", version.split()[0], "start/resume", FULL, "usable", FULL * 95 // 100,
          "auto-compact", FULL * 9 // 10, "forwarded", len(peer.forwarded))


def check(exe, guard, root, peer, case):
    peer.counted, peer.forwarded = [], []
    peer.seeding, peer.exhausted = False, False
    thread = None
    with relay(guard, root, peer) as client:
        if case != "single":
            peer.seeding = True
            with native(exe, root, client, LARGE) as (thread, turn, _):
                for index in range(3):
                    completed, compacted, errors = turn(f"history-{index}", 3 + index)
                    assert completed["status"] == "completed" and not compacted and not errors, completed
            assert len(peer.forwarded) == len(peer.counted) == 3
            peer.counted.clear()
            peer.forwarded.clear()
            peer.seeding = False
        peer.exhausted = case == "exhausted"
        with native(exe, root, client, SMALL, thread) as (_, turn, version):
            completed, compacted, errors = turn(SINGLE if case == "single" else CURRENT)
    checks = [r for r in client.events if r["kind"] == "checked" and r["effective"] == SMALL]
    rejected = [r["rejected"] for r in checks]
    lengths = [n for n, _ in peer.counted]
    assert [r["input"] for r in checks] == [size for _, size in peer.counted]
    if case == "resume":
        assert completed["status"] == "completed" and compacted and not errors, completed
        assert rejected == [True] * (len(checks) - 2) + [False, False]
        summary, answer = peer.forwarded
        assert BLOCK in summary and CURRENT not in summary
        assert SUMMARY in answer and CURRENT in answer and BLOCK not in answer
        assert any(item.get("text") == "done" for item in completed["items"])
        lengths = lengths[:-1]  # The final request answers the pending user question.
    else:
        assert completed["status"] == "failed" and not compacted and errors == [False], completed
        assert completed["error"]["codexErrorInfo"] == "contextWindowExceeded", completed
        assert all(rejected) and not peer.forwarded
    if case == "single":
        assert len(lengths) == 1
    else:
        assert 1 < len(lengths) <= lengths[0] and all(a > b for a, b in zip(lengths, lengths[1:])), lengths
    outcome = (completed.get("error") or {}).get("codexErrorInfo", completed["status"])
    print("PASS", version.split()[0], case, "input items", lengths, "rejected", sum(rejected),
          "forwarded", len(peer.forwarded), "outcome", outcome, "willRetry", errors)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--relay", type=Path,
                        default=Path(__file__).resolve().parents[1] / "Modules/ContextBudgetModule/budget_guard.py")
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    if not args.exe or not args.exe.is_file():
        parser.error("Set --exe to the bundled Codex binary")
    exe = args.exe.resolve()
    if args.scratch:
        args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Responses) as peer:
        assert peer.server_port not in (8081, 8082)
        peer.url, peer.api_key, peer.responses = f"http://127.0.0.1:{peer.server_port}/v1", "", 0
        worker = threading.Thread(target=peer.serve_forever, daemon=True)
        worker.start()
        try:
            check_long_window(exe, args.relay, Path(tmp).resolve() / "long", peer)
            for case in ("resume", "exhausted", "single"):
                check(exe, args.relay, Path(tmp).resolve() / case, peer, case)
        finally:
            peer.shutdown()
            worker.join()
