"""Offline protocol and driver checks. No AgentApp process or model is required."""
from contextlib import redirect_stdout
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

import CheckQueuedDispatchRecovery as fixture
import SessionTaskFixture as tasks
from NativeHistoryFixture import NativeHistory
from TicketSandboxFixture import filesystem_path, native_path


class SessionTaskFixtureTests(unittest.TestCase):
    def test_long_turn_index_and_cleanup(self):
        owner = dict(id="session", threadId="thread", projectId="project")
        bindings = {"first": tasks.key("a"), "second": tasks.key("b")}
        with tasks.temporary_directory(dir=None) as parent:
            with tasks.temporary_directory(dir=parent, prefix="会话 " + "x"*64) as root:
                self.assertEqual(root, native_path(root))
                profile = root / "profile"
                tasks.bind(profile, owner, bindings)
                record = tasks.directory(profile, owner) / (tasks.key("first") + ".json")
                self.assertGreater(len(str(native_path(record))), 260)
                self.assertEqual(json.loads(record.read_bytes()), tasks.claim(owner, "first", bindings["first"]))
                self.assertEqual(tasks.bindings(profile, owner), bindings)
                copied = root / "missing"
                tasks.copy_tree(profile, copied)
                self.assertEqual(tasks.bindings(copied, owner), bindings)
                (tasks.directory(copied, owner) / record.name).unlink()
                self.assertEqual(tasks.bindings(copied, owner), {"second": bindings["second"]})
                self.assertEqual(tasks.bindings(profile, owner), bindings)
            self.assertEqual(list(filesystem_path(parent).iterdir()), [])


class RecoveryFixtureTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        fixture.seed(self.root)

    def rpc(self, *requests):
        stream = io.BytesIO()
        for i, (method, params) in enumerate(requests):
            stream.write(json.dumps(dict(id=i, method=method, params=params)).encode() + b"\n")
        stream.seek(0)
        output = io.StringIO()
        with patch("sys.stdin", buffer=stream), redirect_stdout(output), \
                patch.dict(os.environ, AGENT_QUEUE_FIXTURE_PASS="fixture", GAMESPROUT_CODEX_QUEUE_MODE="manual"):
            fixture.server(self.root)
        replies = [json.loads(row) for row in output.getvalue().splitlines()]
        return [next(r for r in replies if r.get("id") == i) for i in range(len(requests))]

    def test_unknown_local_thread_never_becomes_an_empty_page(self):
        key = "00000000-0000-4000-8000-000000000123"
        index = self.root / "profile/sessions.json"
        rows = fixture.read(index)
        next(s for s in rows["sessions"] if s["id"] == "worker2")["threadId"] = key
        fixture.write(index, rows)
        headers = dict(threadId=key, limit=50, sortDirection="desc", itemsView="notLoaded")
        replies = self.rpc(("thread/turns/list", headers),
                           ("thread/items/list", dict(threadId=key, limit=10, sortDirection="asc")),
                           ("thread/read", dict(threadId=key, includeTurns=False)),
                           ("thread/resume", dict(threadId=key, excludeTurns=True)))
        expected = [(-32600, f"thread not loaded: {key}"),
                    (-32601, "thread/items/list is not supported yet"),
                    (-32600, f"thread not loaded: {key}"),
                    (-32600, f"no rollout found for thread id {key}")]
        for i, (code, message) in enumerate(expected):
            self.assertEqual(replies[i], dict(id=i, error=dict(code=code, message=message)))
        self.assertFalse((self.root / "page-requests.jsonl").exists())
        history = NativeHistory(self.root)
        history.resume(dict(threadId=key, excludeTurns=True), dict(id=key, turns=[]))
        result, finished = history.page("thread/turns/list", headers)
        self.assertEqual(result["data"], [])
        self.assertTrue(finished)

    def test_queue_requires_a_live_or_persisted_thread_even_with_a_saved_entry(self):
        key = "00000000-0000-4000-8000-000000000123"
        path = self.root / "profile/sessions.json"
        data = fixture.read(path)
        next(s for s in data["sessions"] if s["id"] == "worker2").update(threadId=key, provisional=True)
        fixture.write(path, data)
        request = ("thread/queue/list", dict(threadId=key, limit=2))
        missing = dict(code=-32603, message="failed to read thread: invalid thread-store request: "
                       f"no rollout found for thread id {key}")
        self.assertEqual(self.rpc(request), [dict(id=0, error=missing)])
        queue = self.root / "peer-queue.json"
        row = dict(id="queued", input=[dict(type="text", text="saved")])
        fixture.write(queue, {key:row})
        original = queue.read_bytes()
        delete = ("thread/queue/delete", dict(threadId=key, queuedSubmissionId=row["id"]))
        self.assertEqual(self.rpc(request, delete), [dict(id=i, error=missing) for i in range(2)])
        self.assertEqual(queue.read_bytes(), original)
        self.assertFalse((self.root / "peer-queue.jsonl").exists())
        fixture.write(self.root / (key + ".json"), {})
        self.assertEqual(self.rpc(request), [dict(id=0, result=dict(data=[row], nextCursor=None, manualStart=True))])
        self.assertEqual(queue.read_bytes(), original)

    def test_start_materializes_the_thread_in_the_same_connection(self):
        project = self.root / "project"
        tools = ["read_file", "create_file", "ticket_build", "delegate_tasks", "collaboration_request"]
        params = dict(cwd=str(project), runtimeWorkspaceRoots=[str(project), str(project / "qa-second")],
                      sandbox="read-only", approvalPolicy="never", approvalsReviewer="user", config={},
                      dynamicTools=[dict(name=n, type="function", inputSchema={"type":"object"}) for n in tools])
        name = "gamesprout_collaboration_event"
        with patch.object(fixture.uuid, "uuid4") as ident:
            ident.return_value.hex = "sample"
            thread = "worker2-sample"
            header = ("thread/turns/list", dict(threadId=thread, limit=50, sortDirection="desc", itemsView="notLoaded"))
            metadata = ("thread/read", dict(threadId=thread, includeTurns=False))
            replies = self.rpc(("thread/start", params), header, metadata,
                               ("thread/queue/list", dict(threadId=thread, limit=2)),
                               ("turn/start", dict(threadId=thread, input=[], turnTrigger=name,
                                                   toolOutput=dict(name=name, output="{}"))),
                               header, metadata,
                               ("thread/items/list", dict(threadId=thread, sortDirection="asc", limit=10)))
        self.assertEqual(replies[1]["error"], dict(code=-32600, message=(
            f"thread {thread} is not materialized yet; thread/turns/list is unavailable before first user message")))
        self.assertEqual(replies[2]["result"]["thread"]["status"]["type"], "idle")
        self.assertEqual(replies[3]["result"], dict(data=[], nextCursor=None, manualStart=True))
        turn, = replies[5]["result"]["data"]
        self.assertEqual((turn["id"], turn["status"]), ("turn-" + thread, "inProgress"))
        self.assertEqual(replies[6]["result"]["thread"]["status"]["type"], "active")
        item, = replies[7]["result"]["data"]
        self.assertEqual((item["turnId"], item["item"]["name"]), (turn["id"], name))

    def test_real_process_markers_and_early_exit(self):
        launch = subprocess.Popen
        for label, code in [("live", None), ("failed", 5)]:
            script = """import os, sys, time
assert os.environ['AGENTAPP_STARTUP_TRACE'] == '1'
def trace(phase, event, extra=''):
    print(f'AgentApp startup pid={os.getpid()} phase={phase} event={event} elapsed_ms=1{extra}', file=sys.stderr, flush=True)
trace('main', 'begin')
print('private payload', file=sys.stderr)
trace('plugin_before_initialize', 'begin', ' module=2')
"""
            if code is None:
                script += "open('live-ready','wb').close()\ntime.sleep(40)\n"
            else:
                script += """trace('plugin_before_initialize', 'failed', ' module=2')
trace('main', 'failed', ' exit_code=5')
sys.exit(5)
"""
            with patch.object(fixture.subprocess, "Popen", lambda command, **kw: launch(
                    [sys.executable, "-B", "-c", script], **kw)):
                if code is None:
                    fixture.drive("fake", "host", self.root, label, "ready")
                else:
                    with self.assertRaises(AssertionError):
                        fixture.drive("fake", "host", self.root, label, "ready")
            record = fixture.read(self.root / (label + ".startup.json"))
            self.assertGreater(record["pid"], 0)
            self.assertGreaterEqual(record["elapsed_ms"], 0)
            self.assertEqual(record["driver_killed"], code is None)
            self.assertEqual(record["exit_code"], code)
            self.assertNotIn("private", (self.root / (label + ".log")).read_text() + json.dumps(record))
            if code is None:
                self.assertEqual((record["outcome"], record["missing"]), ("markers", []))
                self.assertIsNone(record["first_failed"])
                self.assertEqual(record["last_stage"]["module"], 2)
                self.assertNotEqual(record["returncode"], 0)
            else:
                self.assertEqual((record["outcome"], record["missing"]), ("early_exit", ["ready"]))
                self.assertEqual(record["first_failed"]["phase"], "plugin_before_initialize")
                self.assertEqual(record["last_stage"]["exit_code"], code)
                self.assertEqual(record["returncode"], code)

    def test_descendant_holds_stderr_and_appends_after_cutoff(self):
        app = Mock(pid=42)
        app.poll.return_value = None
        app.wait.return_value = 1
        marker = self.root / "held-ready"
        marker.touch()

        def launch(command, stdout, **kw):
            stdout.write(b"AgentApp startup pid=42 phase=first_update event=end elapsed_ms=11\n")
            stdout.flush()
            # A descendant inherits the same open file description, including
            # its offset. Closing AgentApp does not close this duplicate.
            child = os.dup(stdout.fileno())
            self.addCleanup(os.close, child)
            app.kill.side_effect = lambda: os.write(
                child, b"AgentApp startup pid=42 phase=plugin_release event=failed elapsed_ms=12 module=1\n")
            app.shared = child
            return app

        with patch.object(fixture.subprocess, "Popen", launch):
            fixture.drive("fake", "host", self.root, "held", "ready")
        self.assertEqual(os.lseek(app.shared, 0, os.SEEK_CUR), os.fstat(app.shared).st_size)
        result = fixture.read(self.root / "held.startup.json")
        self.assertIsNone(result["first_failed"])
        self.assertEqual(result["last_stage"]["phase"], "first_update")
        self.assertNotIn("plugin_release", (self.root / "held.log").read_text())

    def test_deadline_and_crash_have_separate_evidence(self):
        for code in (None, -11, 0xC0000005):
            app = Mock(pid=42)
            app.poll.return_value = code
            app.wait.return_value = 1 if code is None else code
            record = self.root / "test.startup.json"
            def kill():
                before = fixture.read(record)
                self.assertIsNone(before["exit_code"])
                self.assertNotIn("returncode", before)
                self.assertEqual(before["outcome"], "timeout")
            app.kill.side_effect = kill
            def launch(command, stdout, **kw):
                stdout.write(b"AgentApp startup pid=42 phase=plugin_discovery event=begin elapsed_ms=1\n"
                             b"AgentApp startup pid=77 phase=main event=end elapsed_ms=2\n"
                             b"AgentApp startup pid=42 phase=private event=begin elapsed_ms=3\n")
                stdout.flush()
                return app
            clock = [0, 0, 40 if code is None else 1, 40 if code is None else 1]
            with patch.object(fixture.subprocess, "Popen", launch), \
                    patch.object(fixture.time, "monotonic", side_effect=clock), self.assertRaises(AssertionError):
                fixture.drive("fake", "host", self.root, "test", "expected")
            result = fixture.read(record)
            self.assertEqual(result["outcome"], "timeout" if code is None else "crash")
            self.assertEqual(result["last_stage"]["phase"], "plugin_discovery")
            self.assertEqual(result["missing"], ["expected"])
            self.assertEqual(result["exit_code"], code)
            self.assertEqual(result["returncode"], app.wait.return_value)
            self.assertEqual(app.kill.call_count, int(code is None))
            app.wait.assert_called_once_with(timeout=6)


if __name__ == "__main__":
    unittest.main()
