"""Exercise the packaged app-server and AgentApp adapter against loopback only."""
import argparse
import contextlib
import hashlib
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import sys
import threading
import time
from types import SimpleNamespace
from urllib.parse import urlsplit

from SessionTaskFixture import temporary_directory
from CheckNativeContextOverflow import AGENT, LARGE, Responses, encode, native


MARKER = "prior-project-only-7921"
SEED = "synthetic-source-4058"
TRAIN = ("check-a-learn", "check-a-repeat")
REUSE = ("check-a-reuse", "check-a-restored")
ADVICE = "AgentApp verified experience:"
# Both page sizes are strictly below the file length and the host's 200-line cap.
OLD, NEW, LINES = 41, 7, 50
MEMORY = """[features]
plugins = false
memories = true
[memories]
version = "v2"
generate_memories = true
use_memories = true
dedicated_tools = true
"""


def sample(name):
    return "".join(f"synthetic-receipt-{name}-{n} ".ljust(450,"x")+"\n"
                   for n in range(1,LINES+1)).encode("ascii")


def prompt(body):
    labels = re.findall(r"check-[ab]-[a-z]+", json.dumps(body["input"]))
    return labels[-1] if labels else None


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
            name = prompt(body)
            if not name:
                return self.send_error(400, "Unexpected background inference")
            answer = "ack-" + name
        item = {"type": "message", "role": "assistant", "id": "msg_" + name, "status": "completed",
                "content": [{"type": "output_text", "text": answer}]}
        if not self.server.exercise_tools and name in TRAIN:
            step = self.server.steps.get(name, 0) + 1
            self.server.steps[name] = step
            target = self.server.workspace / (name + ".txt")
            assert target.read_bytes() == sample(name)
            name += "-" + str(step)
            if step <= 2:
                item = dict(type="function_call", status="completed", id="fc_" + name,
                            name="read_file", call_id="call_" + name,
                            arguments=json.dumps(dict(path=target.name, line_count=OLD if step == 1 else NEW)))
        elif self.server.exercise_tools and name == "check-a-first":
            step = sum(path == self.path for path, _ in self.server.calls)
            # A missing file becomes available independently of the requested
            # page length. Neither successful retry nor page-size change is proof.
            if step == 3:
                (self.server.workspace / "proof.txt").write_bytes(b"local-fixture-content")
            name += "-" + str(step)
            if step <= 3:
                item = dict(type="function_call", status="completed", id="fc_fixture_" + str(step),
                            name="fixture_unknown" if step == 1 else "read_file",
                            call_id="call_fixture_" + str(step),
                            arguments=json.dumps(dict(path="proof.txt", line_count=OLD if step == 2 else NEW)))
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
    assert exe.samefile(agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex"))
    env.update(AGENTAPP_DATA_DIR=str(profile), AGENTAPP_PYTHON=sys.executable,
               USERPROFILE=str(root), HOME=str(root), APPDATA=str(root), LOCALAPPDATA=str(root),
               TEMP=str(profile / "tmp"), TMP=str(profile / "tmp"), TMPDIR=str(profile / "tmp"),
               QT_QPA_PLATFORM="offscreen", PYTHONDONTWRITEBYTECODE="1", GIT_CONFIG_NOSYSTEM="1",
               GIT_CONFIG_GLOBAL=os.devnull, NO_PROXY="127.0.0.1,localhost", HTTP_PROXY="http://127.0.0.1:9",
               HTTPS_PROXY="http://127.0.0.1:9", ALL_PROXY="http://127.0.0.1:9")
    for name in ("CODEX_HOME", "CODEX_SQLITE_HOME"):
        sentinel = root / ("ignored-" + name)
        sentinel.mkdir()
        env[name] = str(sentinel)
    env.update(CODEX_EXEC_SERVER_NOISE_ENVIRONMENT_ID="fixture-invalid",
               GAMESPROUT_CODEX_QUEUE_MODE="auto")
    return [str(agent), f"--plugin-dir={plugins}"], env


def assert_private_home(env):
    for name in ("CODEX_HOME", "CODEX_SQLITE_HOME"):
        assert not any(Path(env[name]).iterdir()), f"Native state redirected by {name}"


def check_learning(profile, thread, calls, expected):
    records = [json.loads(p.read_bytes()) for p in (profile / "project-tool-runs").glob("*/*.json")]
    assert len(records) == 4, [(r["id"], r["status"]) for r in records]
    originals = {r["id"]: r["output"] for r in records}
    seen = set()
    # Both the token counter and the actual upstream inference must see the
    # correct partition. A historical success alone is not a reuse signal.
    for (path, raw), name in zip(calls, (n for n in expected for _ in range(2)), strict=True):
        body = json.loads(raw)
        assert prompt(body) == name, (name, prompt(body))
        if name in TRAIN:
            for item in body["input"]:
                if item.get("type") != "function_call_output" or item.get("call_id") not in originals:
                    continue
                key = item["call_id"]
                value = item["output"]
                # Codex may prepend a duration, but the complete page must survive.
                text = value[-1]["text"] if isinstance(value, list) else value
                assert text.endswith(originals[key]), ("incomplete host receipt", path, key,
                                                        len(text.encode()), len(originals[key].encode()))
                seen.add((key, path.endswith("/input_tokens")))
        notes = [item for item in body["input"] if ADVICE in str(item)]
        if name in REUSE:
            assert len(notes) == 1 and notes[0]["role"] == "developer", (name, notes)
            assert f"read_file returned a full page with line_count={NEW} after {OLD} reached the output limit" in str(notes[0])
            assert "synthetic-receipt" not in str(notes[0]) and ".txt" not in str(notes[0])
        else:
            assert not notes, (name, notes)
        if name.startswith("check-b-"):
            assert b"synthetic-receipt" not in raw

    if TRAIN[0] in expected:
        assert seen == {(key, counting) for key in originals for counting in (True, False)}, seen
    turns = []
    for name in TRAIN:
        smaller, larger = sorted((r for r in records if r["args"]["path"] == name + ".txt"),
                                  key=lambda r:r["args"]["line_count"])
        assert larger["turn"] == smaller["turn"] and larger["turn"]
        digest = hashlib.sha256(sample(name)).hexdigest()
        for row,count,outcome in ((larger,OLD,"output_limit"), (smaller,NEW,"page_limit")):
            assert (row["thread"],row["name"],row["status"]) == (thread,"read_file","completed")
            assert row["args"] == dict(path=name+".txt",line_count=count)
            assert row["effectiveReadControls"] == {"line_count":count}
            visible = re.findall(rf"synthetic-receipt-{name}-(\d+)",row["output"])
            assert NEW <= len(visible) < OLD if count == OLD else len(visible) == NEW
            assert list(map(int,visible)) == list(range(1,len(visible)+1))
            assert row["readPageEvidence"] == dict(version=digest,requested=count,returned=len(visible),outcome=outcome)
        turns.append(hashlib.sha256(larger["turn"].encode()).hexdigest())
    assert turns[0] != turns[1]

    # Read only after the real host exits. Neither the driver nor this peer
    # supplies evidence, a partition, a summary or an RPC to the memory store.
    files = list((profile / "codex/thread-memories").glob("*/memory_summary.md"))
    assert len(files) == 1, "Expected one native partition after two host observations"
    lesson, = json.loads(files[0].read_bytes())
    assert lesson["first"] and [lesson["first"][0], lesson["turn"]] == turns
    assert lesson["first"][1] != lesson["change"]["proof"]
    assert lesson["change"]["recipe"][2:] == [OLD, NEW]
    assert not list(profile.rglob("verified-lessons.json"))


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
        projects.append({"id": name, "name": name, "path": folder.as_posix()})
        profiles.append({"id": "provider-" + name, "name": name, "model": "fixture-" + name,
                         "contextWindow": LARGE, "baseUrl": f"{peer.url}/{name}/v1"})
    (home / "config.toml").write_text(config + MEMORY, encoding="utf-8")
    (profile / "projects.json").write_bytes(encode({"version": 1, "activeProject": "a", "executionMode": "serial", "projects": projects}))
    (profile / "model-services.json").write_bytes(encode({"version": 2, "defaultId": "provider-a", "profiles": profiles}))
    state, client = seed(exe, profile, peer)
    baseline = jobs(home)
    original = summary.read_bytes()
    command, env = prepare_driver(agent, driver, exe, root)
    identity = None
    peer.workspace = root / "a"
    if peer.exercise_tools:
        assert not (peer.workspace / "proof.txt").exists()
        first = ["check-a-first"] * 4 + ["check-b-first", "check-a-switch"]
    else:
        env["AGENT_MEMORY_LEARN"] = "1"
        peer.steps = {}
        for name in TRAIN:
            (peer.workspace / (name+".txt")).write_bytes(sample(name))
        first = ["check-a-first"] + [name for name in TRAIN for _ in range(3)] + [
            "check-a-reuse", "check-b-other", "check-b-first", "check-a-switch"]
    second = ["check-b-resume", "check-a-resume"]
    if not peer.exercise_tools:
        second.append("check-a-restored")
    for expected in (first, second):
        projects = [name.split("-")[1] for name in expected]
        routes = ["b" if name in ("check-b-first", "check-a-switch", "check-b-resume", "check-a-resume")
                  else "a" for name in expected]
        peer.calls = []
        child = subprocess.run(command, env=env, cwd=root,
                               timeout=50, capture_output=True)
        log = child.stdout + child.stderr
        assert child.returncode == 0 and b"Memory isolation turns finished" in log, log[-1800:]
        assert_private_home(env)
        assert [path for path, _ in peer.calls] == [
            f"/{name}/v1/responses{suffix}" for name in routes for suffix in ("/input_tokens", "")], [
                path for path, _ in peer.calls]
        for (_, raw), (project, route) in zip(peer.calls, (pair for pair in zip(projects, routes) for _ in range(2)), strict=True):
            assert MARKER.encode() not in raw and SEED.encode() not in raw, "Foreign memory injected"
            assert json.loads(raw)["model"] == "fixture-" + route
            assert f"local-override-{project}".encode() in raw, "Project config ignored"
            other = "b" if project == "a" else "a"
            assert f"local-override-{other}".encode() not in raw, "Other project instructions injected"
            payload = json.loads(raw)
            assert "learnableReadControls" not in str(payload)
            tools = payload.get("tools", [])
            assert not any("memories" in tool.get("name", "") for tool in tools)
            if peer.exercise_tools and not identity:
                assert any(t.get("type") == "function" and t.get("name") == "read_file" and
                           "line_count" in t["parameters"]["properties"] for t in tools)
        assert jobs(home) == baseline, "Native memory startup claimed background work"
        assert summary.read_bytes() == original
        if peer.exercise_tools:
            calls = [str(json.loads(raw)["input"]) for path, raw in peer.calls if path.endswith("/responses")]
            if not identity:
                assert "previous tool proposal was rejected" in calls[1]
                assert "AgentApp diagnosis" in calls[2]
                assert "local-fixture-content" in calls[3]
                assert all("fixture_unknown" not in call and "X-GameSprout-Correction" not in call
                           for call in calls)
            # Both operations target the same path. Its availability changed.
            records = [json.loads(p.read_bytes()) for p in (profile / "project-tool-runs").glob("*/*.json")]
            assert sorted((r["name"],r["status"],r["args"]["path"],r["args"]["line_count"]) for r in records) == [
                ("read_file","completed","proof.txt",NEW), ("read_file","failed","proof.txt",OLD)]
            assert not any(r.get("readPageEvidence") or r.get("effectiveReadControls") for r in records)
            assert not list(profile.rglob("verified-lessons.json"))
            assert not list((home / "thread-memories").glob("*/memory_summary.md")), "A missing or short file produced a lesson"
            assert all("local-fixture-content" not in call for call, project in zip(calls, projects) if project == "b")
        rows = json.loads((profile / "sessions.json").read_bytes())["sessions"]
        threads = {row["projectId"]: row["threadId"] for row in rows}
        assert set(threads) == {"a", "b"} and all(threads.values()) and threads["a"] != threads["b"]
        if identity:
            assert threads == identity
        identity = threads
        if not peer.exercise_tools:
            assert peer.steps == {name: 3 for name in TRAIN}, peer.steps
            check_learning(profile, threads["a"], peer.calls, expected)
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
    if not peer.exercise_tools:
        print("PASS host observations, native memory reuse and cold restore, project and model isolation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent", type=Path)
    parser.add_argument("driver", type=Path)
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--exercise-tools", action="store_true")
    args = parser.parse_args()
    exe = args.agent.parent / "codex-runtime" / ("codex.exe" if os.name == "nt" else "codex")
    if not exe.is_file():
        parser.error("Missing packaged GameSproutCodex")
    if args.scratch:
        args.scratch.mkdir(parents=True, exist_ok=True)
    with temporary_directory(dir=args.scratch) as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        server.url = f"http://127.0.0.1:{server.server_port}"
        server.exercise_tools = args.exercise_tools
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            check(args.agent.resolve(), args.driver.resolve(), exe.resolve(), Path(tmp).resolve(), server)
        finally:
            server.shutdown()
            worker.join()
