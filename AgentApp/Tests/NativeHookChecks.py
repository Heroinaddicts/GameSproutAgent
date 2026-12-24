"""Run the engineering skill's opt-in hooks with Codex and a loopback Responses peer."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import uuid

from NativeAppServerTests import MODEL, answer, call, confirm, history, native, notification, start_input, thread_options
from NativeCollaboration import delivery, output_text


SCRIPT = Path(__file__).resolve().parents[1] / "Tools/Skills/asset-engineering/scripts/check_hook.py"
ROLE = "artifact_reviewer"
ROOT_FILE = "project data.json"
CHILD_FILE = "child.csv"
BROKEN = '{"repeated":1,"repeated":2}'
GOOD = '{"checked":true}'
CHILD_TASK = "Validate the assigned table."
CHILD_REPLY = "child-verified"


def command(work, action, *args, code=0):
    result = subprocess.run([sys.executable, "-I", "-B", "-S", SCRIPT, action, "--project", work, *args],
                            cwd=work, capture_output=True, timeout=15)
    assert result.returncode == code, (action, result.returncode, result.stderr[:150])
    return json.loads(result.stderr if code == 2 else result.stdout)


def configuration(work, thread):
    return command(work, "config", "--session-id", thread, "--asset", ROOT_FILE,
                   "--agent-type", ROLE, "--agent-asset", CHILD_FILE)


def check_local(work):
    """Negative controls require neither a service nor a model."""
    thread = str(uuid.uuid4())
    basic = command(work, "config", "--session-id", thread, "--asset", ROOT_FILE)
    assert set(basic["hooks"]) == {"Stop", "PreToolUse"}
    assert not (work / ".codex/hooks.json").exists(), "configuration wrote into the project"
    config = configuration(work, thread)
    groups = config["hooks"]
    assert groups["PreToolUse"][0]["matcher"] == "^update_goal$"
    assert groups["SubagentStop"][0]["matcher"] == "^" + ROLE + "$"
    assert all(0 < group[0]["hooks"][0]["timeout"] <= 10 for group in groups.values())
    for asset in ("../escape.json", ".private/file.csv", "credentials.json", "run.cmd", "build.lib"):
        command(work, "config", "--session-id", thread, "--asset", asset, code=2)
    for role in ("default", ".*"):
        command(work, "config", "--session-id", thread, "--asset", ROOT_FILE,
                "--agent-type", role, "--agent-asset", CHILD_FILE, code=2)
    source = work / ROOT_FILE
    source.write_text(BROKEN, encoding="ascii")
    command(work, "check", "--asset", ROOT_FILE, code=1)
    stamp = runpy.run_path(str(SCRIPT))["binding"](work)

    def probe(event, *args, active=False, binding=stamp, **fields):
        request = dict(hook_event_name=event, cwd=str(work), session_id=thread, turn_id="local",
                       stop_hook_active=active, **fields)
        result = subprocess.run([sys.executable, "-I", "-B", "-S", SCRIPT, "run", "--project", work,
                                 "--session-id", thread, "--binding", binding, "--event", event, *args],
                                input=json.dumps(request).encode(), cwd=work, capture_output=True, check=True, timeout=10)
        return json.loads(result.stdout)

    child = ("--asset", ROOT_FILE, "--agent-type", ROLE, "--agent-asset", CHILD_FILE)
    assert probe("SubagentStop", *child, agent_type="reader", agent_id="other") == {}
    assert probe("SubagentStop", *child, agent_type=ROLE, agent_id="selected")["continue"] is False
    for state in ("paused", "blocked"):
        assert probe("PreToolUse", *child, tool_name="update_goal", tool_input={"status": state}) == {}
    complete = dict(tool_name="update_goal", tool_input={"status": "complete"})
    assert probe("PreToolUse", *child, **complete)["hookSpecificOutput"]["permissionDecision"] == "deny"
    source.write_text(GOOD, encoding="ascii")
    stale = "0" * 64
    assert probe("Stop", *child, binding=stale)["continue"] is False
    assert probe("PreToolUse", *child, binding=stale, **complete)["hookSpecificOutput"]["permissionDecision"] == "deny"
    source.write_text(BROKEN, encoding="ascii")
    for name in ("first.lib", "second.a"):
        library = work / name
        data = b"!<arch>\n" + name.encode()
        expected = hashlib.sha256(data).hexdigest()
        inputs = ("--asset", name, "--sha256", expected)
        command(work, "check", *inputs, code=2)
        assert probe("Stop", *inputs)["continue"] is False
        library.write_bytes(data)
        assert command(work, "check", *inputs) == {"verified": True}
        assert probe("Stop", *inputs) == {}
        library.write_bytes(data + b"changed")
        assert command(work, "check", *inputs, code=1) == {"verified": False}
        assert probe("Stop", *inputs)["decision"] == "block"
        assert probe("Stop", *inputs, active=True)["continue"] is False


class Exchange:
    model = MODEL

    def __init__(self, work):
        self.work = work
        self.phase = None
        self.steps = []

    def before_response(self, step):
        # Only the test harness changes the synthetic files. Codex stays read-only.
        if step == "hook-child-repaired":
            (self.work / CHILD_FILE).write_text("a,b\n1,2\n", encoding="ascii")
        if step == "hook-goal-repaired":
            (self.work / ROOT_FILE).write_text(GOOD, encoding="ascii")

    def reply(self, request):
        rows = request["input"]
        # Codex also projects server-owned context as named outputs without a call id.
        outputs = {}
        for row in rows:
            if row["type"] == "function_call_output" and row.get("call_id"):
                assert row["call_id"] not in outputs
                outputs[row["call_id"]] = output_text(row["output"])
        phase = self.phase
        if phase == "children":
            if delivery(rows, False, "NEW_TASK", "/root", "/root/checker", CHILD_TASK):
                if "child-first" not in self.steps:
                    step, item = "child-first", answer("check-child")
                else:
                    step, item = "child-repaired", answer(CHILD_REPLY)
            elif "hook-spawn" not in outputs:
                step, item = "spawn", call("hook-spawn", "spawn_agent", {
                    "task_name": "checker", "agent_type": ROLE, "message": CHILD_TASK, "fork_turns": "none"},
                    namespace="collaboration", encrypted_function_args=[])
            elif not delivery(rows, False, "FINAL_ANSWER", "/root/checker", "/root", CHILD_REPLY):
                assert "hook-wait" not in outputs, "child never provided a corrected result"
                step, item = "wait", call("hook-wait", "wait_agent", {"timeout_ms": 10000}, namespace="collaboration")
            else:
                step, item = "parent", answer("parent-checked")
                self.phase = None
        elif phase == "goal":
            if "hook-denied" not in outputs:
                step, item = "goal-first", call("hook-denied", "update_goal", {"status": "complete"}, namespace="goals")
            elif "hook-allowed" not in outputs:
                assert outputs["hook-denied"] and "repeated" not in outputs["hook-denied"]
                step, item = "goal-repaired", call("hook-allowed", "update_goal", {"status": "complete"}, namespace="goals")
            else:
                assert json.loads(outputs["hook-allowed"])["goal"]["status"] == "complete"
                step, item = "goal-final", answer("goal-verified")
                self.phase = None
        elif phase == "timeout":
            if "hook-timeout-call" not in outputs:
                step, item = "timeout-call", call("hook-timeout-call", "update_goal", {"status": "complete"},
                                                  namespace="goals")
            else:
                assert outputs["hook-timeout-call"]
                step, item = "timeout", answer("could-not-verify")
                self.phase = None
        else:
            assert phase, "unrequested inference after a terminal hook"
            step, item = phase, answer(phase)
            self.phase = "repeated" if phase == "invalid" else None
        assert step not in self.steps
        self.steps.append(step)
        return "hook-" + step, item


def listed(server, **params):
    entry, = server.request("hooks/list", **params)["data"]
    assert not entry["errors"] and not entry["warnings"]
    hooks = entry["hooks"]
    assert all(row["source"] == "project" and row["handlerType"] == "command" and not row["isManaged"]
               for row in hooks)
    assert len(hooks) == 3 and {h["eventName"] for h in hooks} == {"stop", "subagentStop", "preToolUse"}
    return hooks


def trust(server, work, config, *, changed=False):
    """Trust only the exact command generated for this disposable fixture."""
    hooks = listed(server, cwds=[str(work)])
    expected = {event[0].lower() + event[1:]: groups[0]["hooks"][0] for event, groups in config["hooks"].items()}
    for row in hooks:
        handler = expected[row["eventName"]]
        assert row["command"] == handler["command"] and row["timeoutSec"] == handler["timeout"]
    states = {h["eventName"]: h["trustStatus"] for h in hooks}
    if changed:
        assert states == {"stop": "modified", "preToolUse": "modified", "subagentStop": "trusted"}, states
    else:
        assert set(states.values()) == {"untrusted"}, states
    approved = {row["key"]: {"trusted_hash": row["currentHash"]} for row in hooks}
    server.request("config/batchWrite", edits=[{"keyPath": "hooks.state", "mergeStrategy": "upsert",
                                                 "value": approved}], reloadUserConfig=True)
    assert all(row["enabled"] and row["trustStatus"] == "trusted"
               for row in listed(server, cwds=[str(work)]))


def completed(server, mark, thread, turn):
    result = notification(server, mark, "turn/completed", thread)["turn"]
    assert result["id"] == turn and result["status"] == "completed" and not result.get("error")
    events = [(row["method"], row["params"]["run"]) for row in server.events[mark:]
              if row.get("method") in ("hook/started", "hook/completed")
              and row["params"]["threadId"] == thread and row["params"]["turnId"] == turn]
    runs = [run for method, run in events if method == "hook/completed"]
    assert all(run["source"] == "project" and run["executionMode"] == "sync" for run in runs)
    # Codex reuses a handler's id even within one turn. Check ordered pairs, not distinct ids.
    assert [(method, run["id"]) for method, run in events] == [
        (event, run["id"]) for run in runs for event in ("hook/started", "hook/completed")]
    return [(run["eventName"], run["status"]) for run in runs]


def verify(exe, root, peer):
    work, home = root / "hook work", root / "hook-home"
    work.mkdir()
    home.mkdir()
    check_local(work)
    (work / ".git").mkdir()
    (work / ".codex").mkdir()
    (home / "config.toml").write_text(
        f'[projects.{json.dumps(str(work), ensure_ascii=False)}]\ntrust_level = "trusted"\n'
        f'[agents.{ROLE}]\ndescription = "Validate the assigned table"\nconfig_file = "./review.toml"\n',
        encoding="utf-8")
    (home / "review.toml").write_text('developer_instructions = "Validate only the assigned table."\n',
                                      encoding="utf-8")
    options = thread_options(peer, work)
    scenario = peer.exchange = Exchange(work)
    settings = ("features.hooks=true",)
    path = work / ".codex/hooks.json"

    def run(server, thread, phase, expected):
        scenario.phase = phase
        mark = len(server.events)
        turn = start_input(server, thread, "exercise-" + phase)["id"]
        actual = completed(server, mark, thread, turn)
        assert actual == expected and scenario.phase is None, (phase, actual, scenario.steps)

    def resume(server):
        reply = server.request("thread/resume", threadId=thread, excludeTurns=True, **options)
        assert confirm(reply, options) == thread
        assert all(row["trustStatus"] == "trusted" for row in listed(server, threadId=thread))

    try:
        with native(exe, home, peer, settings=settings) as server:
            thread = confirm(server.request("thread/start", **options, historyMode="paginated"), options)
            run(server, thread, "initial", [])
        config = configuration(work, thread)
        path.write_text(json.dumps(config), encoding="utf-8")
        with native(exe, home, peer, settings=settings) as server:
            trust(server, work, config)
            resume(server)
            other = confirm(server.request("thread/start", **options, historyMode="paginated"), options)
            assert other != thread
            run(server, other, "ordinary", [("stop", "completed")])
            run(server, thread, "invalid", [("stop", "blocked"), ("stop", "stopped")])
            (work / ROOT_FILE).unlink()
            run(server, thread, "missing", [("stop", "stopped")])
            (work / ROOT_FILE).write_text(GOOD, encoding="ascii")
            (work / CHILD_FILE).write_text("a,b\n1\n", encoding="ascii")
            run(server, thread, "children", [("stop", "completed")])
            child, = server.pages("thread/list", ancestorThreadId=thread)
            assert child["parentThreadId"] == thread
            _, items = history(server, child["id"])
            prompt, = [item for item in items if item["type"] == "hookPrompt"]
            assert prompt["fragments"][0]["hookRunId"] and "child-repaired" in scenario.steps
            (work / ROOT_FILE).write_text(BROKEN, encoding="ascii")
            scenario.phase = "goal"
            mark = len(server.events)
            goal = server.request("thread/goal/set", threadId=thread, origin="user", objective="Check the selected file",
                                  status="active", tokenBudget=20000)["goal"]
            assert goal["status"] == "active"
            turn = notification(server, mark, "turn/started", thread)["turn"]["id"]
            runs = completed(server, mark, thread, turn)
            assert runs == [("preToolUse", "blocked"), ("preToolUse", "completed"), ("stop", "completed")], runs
            changes = server.events[mark:]
            allowed = next(i for i, row in enumerate(changes) if row["method"] == "hook/completed"
                           and row["params"]["run"]["eventName"] == "preToolUse"
                           and row["params"]["run"]["status"] == "completed")
            assert not any(row["method"] == "thread/goal/updated" and row["params"]["goal"]["status"] == "complete"
                           for row in changes[:allowed]), "goal completed before verification"
            assert server.request("thread/goal/get", threadId=thread)["goal"]["status"] == "complete"
        # A changed command loses native trust. Only the isolated test installs a timeout fixture.
        for event in ("Stop", "PreToolUse"):
            handler = config["hooks"][event][0]["hooks"][0]
            handler.update(timeout=1, command="Start-Sleep -Seconds 5" if os.name == "nt" else "/bin/sleep 5")
        path.write_text(json.dumps(config), encoding="utf-8")
        with native(exe, home, peer, settings=settings) as server:
            trust(server, work, config, changed=True)
            resume(server)
            server.request("thread/goal/set", threadId=thread, origin="user", status="paused",
                           objective="Check the file again")
            run(server, thread, "timeout", [("preToolUse", "blocked"), ("stop", "failed")])
            assert server.request("thread/goal/get", threadId=thread)["goal"]["status"] == "paused"
    finally:
        peer.exchange = None
