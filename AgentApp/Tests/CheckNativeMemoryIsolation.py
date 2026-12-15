"""Exercise the packaged app-server and AgentApp adapter against loopback only."""
import argparse
import contextlib
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
from urllib.parse import urlsplit

from CheckNativeContextOverflow import AGENT, LARGE, Responses, encode, native


MARKER = "prior-project-only-7921"
SEED = "synthetic-source-4058"
MEMORY = """[features]
plugins = false
memories = true
[memories]
version = "v2"
generate_memories = true
use_memories = true
dedicated_tools = true
"""


class Peer(Responses):
    def do_POST(self):
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        body = json.loads(raw)
        self.server.calls.append((self.path, raw))
        if self.path.endswith("/responses/input_tokens"):
            return self.reply(encode({"input_tokens": 316}))
        if self.path == "/v1/responses":  # Unmanaged native controls, including V2 extraction.
            name = str(len(self.server.calls))
            answer = '{"rollout_summary":"","rollout_slug":""}'
        else:
            prompts = re.findall(r"check-[ab]-(?:first|resume|switch)", json.dumps(body["input"]))
            if not prompts:
                return self.send_error(400, "Unexpected background inference")
            name, answer = prompts[-1], "ack-" + prompts[-1]
        item = {"type": "message", "role": "assistant", "id": "msg_" + name, "status": "completed",
                "content": [{"type": "output_text", "text": answer}]}
        if self.server.exercise_tools and name == "check-a-first":
            step = sum(path == self.path for path, _ in self.server.calls)
            name += "-" + str(step)
            if step <= 3:
                item = dict(type="function_call", status="completed", id="fc_fixture_" + str(step),
                            name="fixture_unknown" if step == 1 else "read_file",
                            namespace="mcp__gamesprout_project", call_id="call_fixture_" + str(step),
                            arguments=json.dumps(dict(path="missing.txt" if step == 2 else "proof.txt", line_count=10)))
        result = {"id": "resp_" + name, "status": "completed", "output": [item],
                  "usage": {"input_tokens": 316, "output_tokens": 7, "total_tokens": 323}}
        if not body.get("stream"):
            return self.reply(encode(result))
        events = [{"type": "response.created", "response": {"id": result["id"]}},
                  {"type": "response.output_item.done", "item": item},
                  {"type": "response.completed", "response": result}]
        self.reply(b"".join(b"data: " + encode(event) + b"\n\n" for event in events), "text/event-stream")


def seed(exe, profile, peer):
    # Use the same native server and CODEX_HOME as the product, but without its
    # overrides. Prove the fixture actually injects a foreign memory into input.
    peer.calls = []
    policy = profile / "control.json"
    policy.write_bytes(encode({"agents": {AGENT: {"pinnedContext": {}}}}))
    client = SimpleNamespace(policy=policy, endpoint=urlsplit(peer.url + "/v1"))
    with native(exe, profile, client, LARGE) as (thread, turn, _):
        assert turn(SEED)[0]["status"] == "completed"
    assert any(MARKER.encode() in raw and SEED.encode() in raw for _, raw in peer.calls), "No native injection"
    # Make the synthetic thread eligible for extraction before either project opens.
    state, = (profile / "codex").glob("state_*.sqlite")
    with contextlib.closing(sqlite3.connect(state)) as db:
        count = db.execute("UPDATE threads SET updated_at=updated_at-43200, updated_at_ms=updated_at_ms-43200000 "
                           "WHERE id=? AND memory_mode='enabled'", (thread,)).rowcount
        assert count == 1
        db.commit()
    return state, client


def jobs(home):
    # Even a rejected background request (e.g. HTTP 409 in the relay) would
    # first leave an extraction claim in the native store.
    database, = home.glob("memories_v2_*.sqlite")
    with contextlib.closing(sqlite3.connect(database)) as db:
        return db.execute("SELECT * FROM jobs ORDER BY rowid").fetchall()


def prepare_driver(agent, driver, exe, root):
    profile, plugins = root / "profile", root / "plugins"
    (profile / "tmp").mkdir(parents=True, exist_ok=True)
    shutil.copytree(agent.parent / "Logic/Module", plugins / "Logic/Module", ignore=shutil.ignore_patterns("*.pdb", "*.lib"))
    (plugins / "Logic/View").mkdir()
    shutil.copy2(driver, plugins / "Logic/View")
    env = {k: v for k, v in os.environ.items() if k.upper() in {
        "PATH", "PATHEXT", "SYSTEMROOT", "SYSTEMDRIVE", "WINDIR", "COMSPEC", "PROGRAMFILES",
        "PROGRAMFILES(X86)", "PROGRAMW6432", "PROCESSOR_ARCHITECTURE", "NUMBER_OF_PROCESSORS", "OS"}}
    env.update(AGENTAPP_DATA_DIR=str(profile), AGENTAPP_CODEX_EXE=str(exe), AGENTAPP_PYTHON=sys.executable,
               USERPROFILE=str(root), HOME=str(root), APPDATA=str(root), LOCALAPPDATA=str(root),
               TEMP=str(profile / "tmp"), TMP=str(profile / "tmp"), TMPDIR=str(profile / "tmp"),
               QT_QPA_PLATFORM="offscreen", PYTHONDONTWRITEBYTECODE="1", GIT_CONFIG_NOSYSTEM="1",
               GIT_CONFIG_GLOBAL=os.devnull, NO_PROXY="127.0.0.1,localhost", HTTP_PROXY="http://127.0.0.1:9",
               HTTPS_PROXY="http://127.0.0.1:9", ALL_PROXY="http://127.0.0.1:9")
    return [str(agent), f"--plugin-dir={plugins}"], env


def check(agent, driver, exe, root, peer):
    profile = root / "profile"
    home = profile / "codex"
    summary = home / "memories_v2/memory_summary.md"
    summary.parent.mkdir(parents=True)
    summary.write_text(f"v1\n## User Profile\n{MARKER}\n## User preferences\n## General Tips\n## What's in Memory\n",
                       encoding="utf-8")
    projects, profiles = [], []
    config = 'check_for_update_on_startup=false\nproject_root_markers=[".fixture"]\n[analytics]\nenabled=false\n'
    for name in ("a", "b"):
        folder = root / name
        (folder / ".codex").mkdir(parents=True)
        (folder / ".fixture").touch()
        # This independent setting proves the project layer was actually loaded.
        local = f'developer_instructions="local-override-{name}"\n' + MEMORY
        (folder / ".codex/config.toml").write_text(local, encoding="utf-8")
        config += f'[projects.{json.dumps(str(folder), ensure_ascii=False)}]\ntrust_level="trusted"\n'
        projects.append({"id": name, "name": name, "path": folder.as_posix(), "collaborationMode": "serial"})
        profiles.append({"id": "provider-" + name, "name": name, "model": "fixture-" + name,
                         "contextWindow": LARGE, "baseUrl": f"{peer.url}/{name}/v1"})
    (home / "config.toml").write_text(config + MEMORY, encoding="utf-8")
    (profile / "projects.json").write_bytes(encode({"version": 1, "activeProject": "a", "projects": projects}))
    (profile / "model-services.json").write_bytes(encode({"version": 2, "defaultId": "provider-a", "profiles": profiles}))
    state, client = seed(exe, profile, peer)
    baseline = jobs(home)
    original = summary.read_bytes()
    command, env = prepare_driver(agent, driver, exe, root)
    identity = None
    first = ("aba", "abb")
    if peer.exercise_tools:
        (root / "a/proof.txt").write_text("local-fixture-content", encoding="utf-8")
        first = ("aaaaba", "aaaabb")
    for projects, routes in (first, ("ba", "bb")):
        peer.calls = []
        child = subprocess.run(command, env=env, cwd=root,
                               timeout=50, capture_output=True)
        log = child.stdout + child.stderr
        assert child.returncode == 0 and b"Memory isolation turns finished" in log, log[-1800:]
        assert [path for path, _ in peer.calls] == [
            f"/{name}/v1/responses{suffix}" for name in routes for suffix in ("/input_tokens", "")], [
                path for path, _ in peer.calls]
        for (_, raw), project in zip(peer.calls, (p for p in projects for _ in range(2)), strict=True):
            assert MARKER.encode() not in raw and SEED.encode() not in raw, "Foreign memory injected"
            assert f"local-override-{project}".encode() in raw, "Project config ignored"
            other = "b" if project == "a" else "a"
            assert f"local-override-{other}".encode() not in raw, "Other project instructions injected"
            assert not any("memories" in tool.get("name", "") for tool in json.loads(raw).get("tools", []))
        assert jobs(home) == baseline, "Native memory startup claimed background work"
        assert summary.read_bytes() == original
        if peer.exercise_tools:
            calls = [str(json.loads(raw)["input"]) for path, raw in peer.calls if path.endswith("/responses")]
            if not identity:
                assert "The host rejected" in calls[1]
                assert "AgentApp diagnosis" in calls[2]
                assert "local-fixture-content" in calls[3]
                assert all("gamesprout_rejected_no_execution" not in call and "fixture_unknown" not in call
                           for call in calls)
            # One denied selection, two real MCP receipts. Reading a different
            # target cannot prove that the initial operation was repaired.
            records = [json.loads(p.read_bytes()) for p in (profile / "project-tool-runs").glob("*/*.json")]
            assert sorted((r["name"], r["status"], r["args"]["path"]) for r in records) == [
                ("read_file", "completed", "proof.txt"), ("read_file", "failed", "missing.txt")]
            assert not list(profile.rglob("verified-lessons.json"))
            assert all("local-fixture-content" not in call for call, project in zip(calls, projects) if project == "b")
        rows = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        threads = {row["projectId"]: row["threadId"] for row in rows}
        assert set(threads) == {"a", "b"} and all(threads.values()) and threads["a"] != threads["b"]
        if identity:
            assert threads == identity
        identity = threads
        with contextlib.closing(sqlite3.connect(state)) as db:
            modes = dict(db.execute("SELECT id,memory_mode FROM threads"))
            assert all(modes[thread] == "disabled" for thread in threads.values()), modes
        env["AGENT_MEMORY_RESTART"] = "1"

    # Remove the app overrides. The very same prior thread should now be selected
    # for extraction without the new user turn mentioning it.
    peer.calls = []
    with native(exe, profile, client, LARGE) as (_, turn, _):
        assert turn("after-probe")[0]["status"] == "completed"
        deadline = time.monotonic() + 5
        while not any(SEED.encode() in raw for _, raw in peer.calls):
            assert time.monotonic() < deadline, "Control did not submit the eligible historical thread"
            time.sleep(.05)
    assert jobs(home) != baseline
    print("PASS native injection/extraction controls, two projects, hot model change, cold resume")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--exercise-tools", action="store_true")
    args = parser.parse_args()
    bundled = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    exe = bundled if bundled.is_file() else Path(os.getenv("AGENTAPP_CODEX_EXE", ""))
    if not exe.is_file():
        parser.error("Build the paired codex-runtime or set AGENTAPP_CODEX_EXE")
    if args.scratch:
        args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        server.url = f"http://127.0.0.1:{server.server_port}"
        server.exercise_tools = args.exercise_tools
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            check(args.agent.resolve(), args.driver.resolve(), exe.resolve(), Path(tmp).resolve(), server)
        finally:
            server.shutdown()
            worker.join()
