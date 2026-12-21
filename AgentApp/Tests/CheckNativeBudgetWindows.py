"""Run the actual host and packaged Codex against isolated, counted loopback models."""
import argparse
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tempfile
import threading
import time

from CheckNativeMemoryIsolation import Responses, assert_private_home, encode, prepare_driver
from CheckQueuedDispatchRecovery import STARTUP
from TicketSandboxFixture import filesystem_path


WINDOWS = {"a": (8192, 2048), "b": (131072, 16384), "c": (1048576, 16384)}
# First two totals cross the safe input ceiling but remain below 90% of
# the raw window. The third model must not compact at a small catalog default.
USAGE = {"check-a-first": (6000, 512), "check-b-first": (112000, 3500),
         "check-c-first": (310000, 100), "check-c-resume": (950000, 100)}
WINDOW_TRACE = re.compile(rb"BudgetWindow turn=\d+ phase=(?:wait_session|select_profile|send|wait_ack|ack|failed|finished) turn_ms=\d+")


def remove_scratch(root):
    # Git pack files can be read-only on Windows. Normalize our own files before
    # the single removal pass, without following junctions or changing shared files.
    def clear_readonly(path):
        info = path.lstat()
        if info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            return
        if stat.S_ISDIR(info.st_mode):
            for child in path.iterdir():
                clear_readonly(child)
        elif (stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and
              info.st_file_attributes & stat.FILE_ATTRIBUTE_READONLY):
            path.chmod(stat.S_IWRITE)

    if os.name == "nt":
        root = filesystem_path(root)
        clear_readonly(root)
    shutil.rmtree(root)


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
            self.reply(encode({"input_tokens": size}))
            return self.server.mark(f"count_reply route={route}")
        self.server.sent.append((route, name, data))
        item = {"type": "message", "role": "assistant", "id": "msg_" + name, "status": "completed",
                "content": [{"type": "output_text", "text": "ack-" + name}]}
        result = {"id": "resp_" + name, "status": "completed", "output": [item],
                  "usage": {"input_tokens": size, "output_tokens": output, "total_tokens": size + output}}
        events = [{"type": "response.created", "response": {"id": result["id"]}},
                  {"type": "response.output_item.done", "item": item},
                  {"type": "response.completed", "response": result}]
        self.reply(b"".join(b"data: " + encode(event) + b"\n\n" for event in events), "text/event-stream")
        self.server.mark(f"response_reply route={route} compact={int(compact)}")


def run_round(command, env, root, peer, number):
    start = time.monotonic()
    counts, calls = len(peer.counted), len(peer.sent)
    timeline = []
    pid = 0

    def mark(stage, quiet=False):
        line = (f"NativeBudgetWindows round={number} pid={pid} round_ms={int((time.monotonic() - start) * 1000)} "
                f"counts={len(peer.counted) - counts} responses={len(peer.sent) - calls} {stage}")
        timeline.append(line)
        if not quiet:
            print(line, flush=True)

    peer.mark = mark
    child = subprocess.Popen(command, env=env, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    pid = child.pid
    deadline = time.monotonic() + 60
    mark(f"started scratch={root.name}")

    # Keep both pipes and the original single deadline. A descendant can hold a
    # pipe open even after the host exits. Capture progress without waiting for EOF.
    def drain(pipe, lines):
        with pipe:
            for raw in pipe:
                lines.append(raw)
                line = raw.rstrip(b"\r\n")
                startup = STARTUP.fullmatch(line)
                if startup and int(startup[1]) == pid:
                    mark(line.decode("ascii"), quiet=startup[2].startswith(b"plugin_"))
                elif WINDOW_TRACE.fullmatch(line):
                    mark(line.decode("ascii"))

    stdout, stderr = [], []
    readers = [threading.Thread(target=drain, args=pair, daemon=True)
               for pair in ((child.stdout, stdout), (child.stderr, stderr))]
    try:
        for reader in readers:
            reader.start()
        child.wait(timeout=max(0, deadline - time.monotonic()))
        mark(f"exited returncode={child.returncode}")
        for reader in readers:
            reader.join(max(0, deadline - time.monotonic()))
            if reader.is_alive():
                raise subprocess.TimeoutExpired(command, 60)
        mark("pipes_closed")
    except subprocess.TimeoutExpired as exc:
        exc.cmd = "AgentAppTestHost"
        mark(f"timeout exit_at_cutoff={child.poll()} stdout_pending={readers[0].is_alive()} "
             f"stderr_pending={readers[1].is_alive()}")
        raise
    finally:
        print("Last host stage", next((s for s in reversed(timeline) if " phase=" in s), "none"), flush=True)
        if child.poll() is None:
            child.kill()
            mark(f"terminated returncode={child.wait()}")
        # Keep only typed trace fields. Never copy arbitrary host output to CTest.
        (root / f"round-{number}.log").write_text("\n".join(timeline) + "\n", encoding="utf-8")
    assert_private_home(env)
    log = b"".join(stdout + stderr)
    assert child.returncode == 0 and b"turns finished" in log, child.returncode


def check(agent, driver, exe, root, peer):
    command, env = prepare_driver(agent, driver, exe, root)
    env["AGENT_WINDOW_TEST"] = "1"
    env["AGENTAPP_STARTUP_TRACE"] = "1"
    profile = root / "profile"
    home = profile / "codex"
    home.mkdir()
    config = 'check_for_update_on_startup=false\n[analytics]\nenabled=false\n[features]\nplugins=false\n'
    projects, profiles = [], []
    for route, (window, reserve) in WINDOWS.items():
        folder = root / route
        folder.mkdir()
        config += f'[projects.{json.dumps(str(folder), ensure_ascii=False)}]\ntrust_level="trusted"\n'
        projects.append({"id": route, "name": route, "path": folder.as_posix()})
        profiles.append({"id": "provider-" + route, "name": route, "model": "fixture-" + route,
                         "contextWindow": window, "maxOutputTokens": reserve,
                         "baseUrl": f"http://127.0.0.1:{peer.server_port}/{route}/v1"})
    (home / "config.toml").write_text(config, encoding="utf-8")
    (profile / "projects.json").write_bytes(encode({"version": 1, "activeProject": "a", "executionMode": "serial", "projects": projects}))
    (profile / "model-services.json").write_bytes(encode({"version": 2, "defaultId": "provider-a", "profiles": profiles}))
    peer.sent, peer.counted = [], []
    threads = None
    for number in (1, 2):
        run_round(command, env, root, peer, number)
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
    exe = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    if not exe.is_file():
        parser.error("Missing packaged GameSproutCodex")
    args.scratch.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(dir=args.scratch)).resolve()
    try:
        with ThreadingHTTPServer(("127.0.0.1", 0), Model) as peer:
            worker = threading.Thread(target=peer.serve_forever, daemon=True)
            worker.start()
            try:
                check(args.agent.resolve(), args.driver.resolve(), exe.resolve(), root, peer)
            finally:
                peer.shutdown()
                worker.join()
    except BaseException:
        print(f"NativeBudgetWindows evidence under scratch/{root.name}", flush=True)
        if os.path.lexists(root / "plugins"):
            remove_scratch(root / "plugins")
        raise
    else:
        if os.name == "nt":
            # Exercise cleanup even when the offline runtime leaves no Git objects.
            sample = root / "readonly-fixture" / "pack.idx"
            sample.parent.mkdir()
            sample.write_bytes(b"fixture")
            sample.chmod(stat.S_IREAD)
        remove_scratch(root)
        assert not os.path.lexists(root), root
