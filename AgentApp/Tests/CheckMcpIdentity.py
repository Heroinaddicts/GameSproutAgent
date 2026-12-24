"""Run SDK transport checks, then prove task ownership with the packaged kernel."""
import argparse
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import runpy
import subprocess
import tempfile
import threading
import time

from NativeAppServerTests import (Responses, MODEL, native, start_input, notification, thread_options,
                                  answer, call, output_text, confirm)
from ReaInspection import windows_arch


class Identity:
    model = MODEL

    def before_response(self, step):
        pass

    def reply(self, body):
        steps = [row for row in body["input"] if row.get("type") == "function_call_output"]
        if not steps:
            offered = {tool.get("name") for tool in body["tools"]}
            assert "mcp__identity" in offered
            return "check", call("ok-call", "observe", {"hold": False}, namespace="mcp__identity")
        result, = steps
        assert result["call_id"] == "ok-call" and "identity-ok" in output_text(result["output"])
        if "done" in self.peer.steps:
            return "hold", call("hold-call", "observe", {"hold": True}, namespace="mcp__identity")
        return "done", answer("task-finished")


def exercise(exe, root, peer, node, package):
    def events():
        return [json.loads(line) for line in log.read_bytes().splitlines()] if log.exists() else []

    peer.exchange = Identity()
    peer.exchange.peer = peer
    log = root / "identity.jsonl"
    script = Path(__file__).with_name("McpIdentity.mjs").resolve()
    work = root / "project"
    work.mkdir()
    options = thread_options(peer, work)
    options["config"]["mcp_servers"] = dict(identity=dict(
        command=str(node), cwd=str(package), enabled=True, required=True, env_vars=[],
        args=["--permission", f"--allow-fs-read={package}", f"--allow-fs-read={script}",
              f"--allow-fs-write={log}", "--no-addons", "--no-global-search-paths", str(script), str(log)],
        enabled_tools=["observe"], omit_tools_from=["code_mode", "deferred"], startup_readiness="connection"))
    with native(exe, root, peer, settings=["features.mcp_2026_07_28=true"]) as server:
        thread = confirm(server.request("thread/start", **options), options)
        index = len(server.events)
        turn = start_input(server, thread, "Read the local result.")
        done = notification(server, index, "turn/completed", thread)["turn"]
        assert done["id"] == turn["id"] and done["status"] == "completed"
        index = len(server.events)
        turn = start_input(server, thread, "Start a cancellable operation.")
        deadline = time.monotonic() + 15
        while not any(row["event"] == "get" and row["hold"] for row in events()):
            if not peer.errors.empty():
                raise peer.errors.get()
            assert time.monotonic() < deadline, "no poll of the in-flight task"
            time.sleep(.025)
        server.request("turn/interrupt", threadId=thread, turnId=turn["id"])
        stopped = notification(server, index, "turn/completed", thread)["turn"]
        assert stopped["id"] == turn["id"] and stopped["status"] == "interrupted"
    records = events()
    print("Task identity", records, flush=True)
    assert peer.steps == ["check", "done", "hold"]
    assert [r["hold"] for r in records if r["event"] == "call"] == [False, True]
    assert {r["hold"] for r in records if r["event"] == "get"} == {False, True}
    assert [r["hold"] for r in records if r["event"] == "cancel"] == [True]
    for row in records:
        if row["event"] == "open":
            assert row["new"] and row["era"] == "modern"
        elif row["event"] == "release":
            assert row["known"]
        elif row["event"] == "call":
            assert row["live"] and all(row["present"]) and row["expectedCall"]
        else:
            assert row["live"] and all(row["same"])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    app = Path(__file__).resolve().parents[1]
    runtime = app.parent / "runtime/rea"
    node, package = runtime / "node.exe", runtime / "node_modules/rea-agents"
    installer = runpy.run_path(str(app / "Tools/REA/install.py"))
    installer["check_node"](node, windows_arch())
    installer["check_package"](package)
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="task-") as folder, \
            ThreadingHTTPServer(("127.0.0.1", 0), Responses) as peer:
        root = Path(folder)
        env = {k: v for k, v in os.environ.items() if k.upper() in {"SYSTEMROOT", "WINDIR", "SYSTEMDRIVE"}}
        subprocess.run([node, "--no-global-search-paths", app / "Tools/REA/Mcp/check.mjs", package],
                       env=env, cwd=root, check=True, timeout=60)
        subprocess.run([node, "--no-global-search-paths", app / "Tools/REA/Mcp/check-native.mjs",
                        package, args.exe.resolve(strict=True), root],
                       env=env, cwd=root, check=True, timeout=60)
        peer.lock, peer.errors, peer.steps = threading.Lock(), queue.Queue(), []
        worker = threading.Thread(target=peer.serve_forever)
        worker.start()
        try:
            exercise(args.exe.resolve(strict=True), root, peer, node, package)
        finally:
            peer.shutdown()
            worker.join()
        if not peer.errors.empty():
            raise peer.errors.get()


if __name__ == "__main__":
    main()
