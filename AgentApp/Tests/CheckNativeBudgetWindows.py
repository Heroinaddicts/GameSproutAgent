"""Run the actual host and packaged Codex against isolated, counted loopback models."""
import argparse
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import threading

from CheckNativeMemoryIsolation import Responses, encode, prepare_driver


WINDOWS = {"a": (8192, 2048), "b": (131072, 16384), "c": (1048576, 16384)}
# First two totals cross the safe input ceiling but remain below 90% of
# the raw window. The third model must not compact at a small catalog default.
USAGE = {"check-a-first": (6000, 512), "check-b-first": (112000, 3500),
         "check-c-first": (310000, 100), "check-c-resume": (950000, 100)}


class Model(Responses):
    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        route = self.path.split("/")[1]
        if route not in WINDOWS or len(self.server.sent) > 14:
            return self.send_error(400)
        text = json.dumps(data["input"])
        meta = json.loads(data.get("client_metadata", {}).get("x-codex-turn-metadata", "{}"))
        compact = meta.get("request_kind") == "compaction"
        labels = re.findall(r"check-[abc]-[a-z]+", text)
        name = "compact-" + route if compact else labels[-1] if labels else "unexpected"
        size, output = USAGE.get(name, (316, 7))
        if self.path.endswith("/responses/input_tokens"):
            self.server.counted.append((route, data["input"]))
            return self.reply(encode({"input_tokens": size}))
        self.server.sent.append((route, name, data))
        item = {"type": "message", "role": "assistant", "id": "msg_" + name, "status": "completed",
                "content": [{"type": "output_text", "text": "ack-" + name}]}
        result = {"id": "resp_" + name, "status": "completed", "output": [item],
                  "usage": {"input_tokens": size, "output_tokens": output, "total_tokens": size + output}}
        events = [{"type": "response.created", "response": {"id": result["id"]}},
                  {"type": "response.output_item.done", "item": item},
                  {"type": "response.completed", "response": result}]
        self.reply(b"".join(b"data: " + encode(event) + b"\n\n" for event in events), "text/event-stream")


def check(agent, driver, exe, root, peer):
    command, env = prepare_driver(agent, driver, exe, root)
    env["AGENT_WINDOW_TEST"] = "1"
    profile = root / "profile"
    home = profile / "codex"
    home.mkdir()
    config = 'check_for_update_on_startup=false\n[analytics]\nenabled=false\n'
    projects, profiles = [], []
    for route, (window, reserve) in WINDOWS.items():
        folder = root / route
        folder.mkdir()
        config += f'[projects.{json.dumps(str(folder), ensure_ascii=False)}]\ntrust_level="trusted"\n'
        projects.append({"id": route, "name": route, "path": folder.as_posix(), "collaborationMode": "serial"})
        profiles.append({"id": "provider-" + route, "name": route, "model": "fixture-" + route,
                         "contextWindow": window, "maxOutputTokens": reserve,
                         "baseUrl": f"http://127.0.0.1:{peer.server_port}/{route}/v1"})
    (home / "config.toml").write_text(config, encoding="utf-8")
    (profile / "projects.json").write_bytes(encode({"version": 1, "activeProject": "a", "projects": projects}))
    (profile / "model-services.json").write_bytes(encode({"version": 2, "defaultId": "provider-a", "profiles": profiles}))
    peer.sent, peer.counted = [], []
    threads = None
    for _ in range(2):
        child = subprocess.run(command, env=env, cwd=root, timeout=60, capture_output=True)
        log = child.stdout + child.stderr
        assert child.returncode == 0 and b"turns finished" in log, ([n for _, n, _ in peer.sent], log[-1500:])
        sessions = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        current = {s["projectId"]: s["threadId"] for s in sessions}
        assert set(current) == WINDOWS.keys() and all(current.values()) and len(set(current.values())) == 3
        assert threads is None or current == threads
        threads = current
        env["AGENT_MEMORY_RESTART"] = "1"
    assert peer.counted == [(route, data["input"]) for route, _, data in peer.sent]
    for route, (_, reserve) in WINDOWS.items():
        sent = [(n, data) for r, n, data in peer.sent if r == route]
        names = [n for n, _ in sent]
        expected = {"a": ["check-a-first", "compact-a", "check-a-next"],
                    "b": ["check-b-first", "compact-b", "check-b-resume"],
                    "c": ["check-c-first", "check-c-resume", "compact-c", "check-c-last"]}
        assert names == expected[route], names
        assert all(data["max_output_tokens"] == reserve for _, data in sent)
        last = json.dumps(sent[-1][1]["input"])
        assert "ack-compact-" + route in last and names[-1] in last and "ack-" + names[0] not in last
        print("PASS", WINDOWS[route], names)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    bundled = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    exe = bundled if bundled.is_file() else Path(os.getenv("AGENTAPP_CODEX_EXE", ""))
    if not exe.is_file():
        parser.error("Build the paired codex-runtime or set AGENTAPP_CODEX_EXE")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Model) as peer:
        worker = threading.Thread(target=peer.serve_forever, daemon=True)
        worker.start()
        try:
            check(args.agent.resolve(), args.driver.resolve(), exe.resolve(), Path(tmp).resolve(), peer)
        finally:
            peer.shutdown()
            worker.join()
