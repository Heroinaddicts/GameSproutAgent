"""Compare the v2 history and manual queue fixtures with the packaged app-server."""
import argparse
from contextlib import contextmanager
from copy import deepcopy
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time
from unittest.mock import patch
import uuid

from CheckNativeContextOverflow import MODEL, SUMMARY, Responses, ThreadingHTTPServer
from NativeHistoryFixture import NativeHistory, PAGES, UnavailableHistory
from NativeQueueFixture import NativeQueue, UnavailableQueue, message_id

ACTOR = "contract"


@contextmanager
def loopback():
    # The same fixed SSE responses as the native context tests. Never log input.
    with ThreadingHTTPServer(("127.0.0.1", 0), Responses) as peer:
        peer.handle_error = lambda *_: setattr(peer, "failed", True)
        peer.failed = peer.exhausted = peer.seeding = False
        peer.counted, peer.forwarded = [], []
        peer.synthetic_input, peer.responses = None, 0
        worker = threading.Thread(target=peer.serve_forever, daemon=True)
        worker.start()
        try:
            yield peer
        finally:
            peer.shutdown()
            worker.join()
        assert not peer.failed, "loopback fixture failed"


def environment(root):
    env = {k: v for k, v in os.environ.items() if k.upper() in {
        "PATH", "PATHEXT", "SYSTEMROOT", "SYSTEMDRIVE", "WINDIR", "COMSPEC", "PROGRAMFILES",
        "PROGRAMFILES(X86)", "PROGRAMW6432", "PROCESSOR_ARCHITECTURE", "NUMBER_OF_PROCESSORS", "OS"}}
    for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "XDG_CONFIG_HOME", "XDG_DATA_HOME",
                "XDG_CACHE_HOME", "TEMP", "TMP", "TMPDIR"):
        env[key] = str(root)
    env.update(CODEX_HOME=str(root / "home"), GAMESPROUT_CODEX_QUEUE_MODE="manual",
               GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, GIT_CEILING_DIRECTORIES=str(root),
               NO_PROXY="127.0.0.1", HTTP_PROXY="http://127.0.0.1:9", HTTPS_PROXY="http://127.0.0.1:9",
               ALL_PROXY="http://127.0.0.1:9")
    return env


class Server:
    def __init__(self, proc, deadline):
        self.proc, self.deadline = proc, deadline
        self.sequence = 0
        self.inbox = queue.Queue()
        self.events = []

    def read(self):
        try:
            for line in self.proc.stdout:
                self.inbox.put(json.loads(line))
        except (ValueError, OSError):
            pass
        finally:
            self.inbox.put(None)

    def send(self, packet):
        self.proc.stdin.write(json.dumps(packet).encode() + b"\n")
        self.proc.stdin.flush()

    def receive(self, method, until):
        remaining = min(self.deadline, until) - time.monotonic()
        try:
            message = self.inbox.get(timeout=max(0, remaining))
        except queue.Empty:
            raise AssertionError(method + " timed out") from None
        assert remaining > 0 and isinstance(message, dict), method + " closed or invalid response"
        if "method" in message:
            assert "id" not in message, method + " unexpected server request"
            if message["method"] in ("turn/started", "item/completed", "turn/completed"):
                self.events.append(message)
            return None
        return message

    def request(self, method, params, error=None):
        self.sequence += 1
        self.send(dict(id=self.sequence, method=method, params=params))
        until = time.monotonic() + 15
        while (reply := self.receive(method, until)) is None:
            pass
        assert reply.get("id") == self.sequence, method + " mismatched request ID"
        if error is not None:
            actual = reply.get("error", {})
            assert "result" not in reply and actual.get("code") == error["code"], method + " error code"
            assert actual.get("message") == error["message"], method + " error message"
            return
        assert "error" not in reply and "result" in reply, method + " unexpected error"
        return reply["result"]

    def event(self, method, thread):
        until = time.monotonic() + 15
        while not self.events:
            assert self.receive(method, until) is None, method + " unexpected RPC response"
        event = self.events.pop(0)
        assert event["method"] == method and event["params"]["threadId"] == thread, method + " identity"
        return event["params"]


@contextmanager
def native(exe, root, peer, deadline):
    provider = ('model_providers.gamesprout={name="AgentApp",wire_api="responses",supports_websockets=false,'
                'request_max_retries=0,stream_max_retries=0,'
                f'base_url="http://127.0.0.1:{peer.server_port}/v1"}}')
    settings = ['model_provider="gamesprout"', provider, 'web_search="disabled"', 'project_doc_max_bytes=0',
                'skills.bundled.enabled=false', 'analytics.enabled=false', 'check_for_update_on_startup=false',
                'agents.enabled=false', 'memories.generate_memories=false', 'memories.use_memories=false']
    settings.extend(f"features.{flag}=false" for flag in (
        "plugins", "apps", "hooks", "memories", "multi_agent_v2", "shell_snapshot", "shell_tool",
        "unbounded_connection_retries"))
    args = [exe, *(arg for setting in settings for arg in ("-c", setting)), "app-server", "--listen", "stdio://"]
    with subprocess.Popen(args, env=environment(root), cwd=root / "work", stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as proc:
        server = Server(proc, deadline)
        reader = threading.Thread(target=server.read, daemon=True)
        reader.start()
        try:
            info = server.request("initialize", dict(clientInfo=dict(name="gamesprout_agent", version="0.1"),
                                                    capabilities=dict(experimentalApi=True, requiredHumanApproval=True)))
            assert Path(info["codexHome"]).samefile(root / "home"), "unexpected CODEX_HOME"
            server.send(dict(method="initialized"))
            yield server
        finally:
            try:
                proc.stdin.close()
                proc.wait(timeout=6)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
                reader.join(timeout=2)
        assert not reader.is_alive() and proc.returncode == 0, "app-server shutdown"
        assert not server.events, "unexpected turn notification"


def settings(root):
    return dict(model=MODEL, modelProvider="gamesprout", cwd=str(root / "work"),
                runtimeWorkspaceRoots=[str(root / "work")], approvalPolicy="never", sandbox="read-only")


def metadata(server, thread, status):
    snapshot = server.request("thread/read", dict(threadId=thread, includeTurns=False))["thread"]
    assert snapshot["id"] == thread and snapshot["turns"] == [], "metadata identity or hydration"
    assert snapshot["status"]["type"] == status, "metadata status"


def page_params(thread, method, turn=None):
    # A one-row limit forces both cursor types, including the earlier turn's
    # own last item. The fixture's 'finished' flag is a UI barrier, not EOF.
    params = dict(threadId=thread, limit=1, sortDirection="asc")
    if method == PAGES[0]:
        params.update(sortDirection="desc", itemsView="notLoaded")
    elif turn:
        params.update(turnId=turn)
    return params


def denied_queue(server, fixture, method, params, fixture_params=None):
    try:
        fixture.request(method, fixture_params or params, ACTOR)
    except UnavailableQueue as exc:
        server.request(method, params, exc.error)
    else:
        raise AssertionError(method + " fixture accepted an unavailable thread")


def unavailable(server, history, fixture, root, thread):
    if thread in history.unmaterialized:
        metadata(server, thread, "idle")
        check_queue(server, fixture, thread)
    else:
        server.request("thread/read", dict(threadId=thread, includeTurns=False),
                       UnavailableHistory("thread/read", thread).error)
        denied_queue(server, fixture, "thread/queue/list", dict(threadId=thread, limit=2))
    for method in PAGES:
        params = page_params(thread, method)
        try:
            history.page(method, params)
        except UnavailableHistory as exc:
            server.request(method, params, exc.error)
        else:
            raise AssertionError(method + " fixture invented an empty page")
    missing = UnavailableHistory("thread/resume", thread).error
    server.request("thread/resume", dict(settings(root), threadId=thread, excludeTurns=True), missing)


def compare_pages(server, history, thread, method, turn=None):
    native_params = page_params(thread, method, turn)
    fixture_params = native_params.copy()
    seen = set()
    while True:
        expected, _ = history.page(method, fixture_params)
        actual = server.request(method, native_params)
        rows = actual["data"]
        assert isinstance(rows, list) and len(rows) == len(expected["data"]) <= 1, method + " page size"
        for row, ref in zip(rows, expected["data"]):
            if method == PAGES[0]:
                for key in ("id", "clientTurnId", "itemsView", "items", "status"):
                    assert row[key] == ref[key], method + " header " + key
            else:
                assert row["turnId"] == ref["turnId"], method + " item owner"
                for key in ("startedAtMs", "completedAtMs"):
                    assert row[key] is None or type(row[key]) is int, method + " timing"
                assert row["item"] == ref["item"], method + " item differs from live notification"
        cursor = actual["nextCursor"]
        assert (cursor is None) == (expected["nextCursor"] is None), method + " cursor boundary"
        if cursor is None:
            return
        assert rows and isinstance(cursor, str) and cursor and cursor not in seen, method + " cursor cycle"
        seen.add(cursor)
        native_params["cursor"] = cursor
        fixture_params["cursor"] = expected["nextCursor"]


def resume(server, root, thread, turns, pending):
    # Detached recovery queries history before the foreground reopens it.
    history, loaded = NativeHistory(root), set()
    queue_fixture = NativeQueue(root, loaded)
    history.turns[thread] = turns
    metadata(server, thread, "notLoaded")
    compare_pages(server, history, thread, PAGES[0])
    if turns:
        compare_pages(server, history, thread, PAGES[1], turns[0]["id"])
    check_queue(server, queue_fixture, thread, pending)
    denied_queue(server, queue_fixture, "thread/queue/start", start_params(root, thread, pending[0]),
                 start_params(root, thread, pending[1]))
    params = dict(settings(root), threadId=thread, excludeTurns=True)
    ref = dict(id=thread, turns=turns)
    history.resume(params, ref)
    response = server.request("thread/resume", params)
    assert response["modelProvider"] == "gamesprout" and response["model"] == MODEL, "unexpected model route"
    restored = response["thread"]
    assert restored["id"] == ref["id"] and restored["turns"] == ref["turns"] == [], "resume hydration"
    assert restored["status"]["type"] == "idle", "resume status"
    loaded.add(thread)
    for method in PAGES:
        compare_pages(server, history, thread, method)
    for turn in turns:
        compare_pages(server, history, thread, PAGES[1], turn["id"])
    check_queue(server, queue_fixture, thread, pending)
    return queue_fixture


def check_queue(server, fixture, thread, pending=None):
    method, params = "thread/queue/list", dict(threadId=thread, limit=2)
    actual = server.request(method, params)
    ref = fixture.request(method, params, ACTOR)
    for page, row in zip((actual, ref), pending or (None, None)):
        assert page["manualStart"] is True and page["nextCursor"] is None, "manual queue capability"
        assert page["data"] == ([row] if row else []), "queue identity or content changed"


def enqueue(server, fixture, thread, text):
    check_queue(server, fixture, thread)
    key = message_id(ACTOR, thread, text, str(uuid.uuid4()))
    params = dict(threadId=thread, input=[dict(type="text", text=text)], clientUserMessageId=key)
    method = "thread/queue/add"
    row = server.request(method, params)["queuedSubmission"]
    ref = fixture.request(method, params, ACTOR)["queuedSubmission"]
    # Each peer allocates its own opaque ID. Only the wire's empty text_elements
    # is optional in the adapter's verifiedText.
    assert isinstance(row["id"], str) and row["id"].strip(), "missing queued submission"
    normalized = deepcopy(row)
    if normalized["input"][0].get("text_elements") == []:
        del normalized["input"][0]["text_elements"]
    assert normalized == dict(ref, id=row["id"]), "queue/add changed the input"
    check_queue(server, fixture, thread, (row, ref))
    return row, ref


def start_params(root, thread, row):
    turn = dict(threadId=thread, input=[], clientUserMessageId=row["clientUserMessageId"],
                cwd=str(root / "work"), model=MODEL, approvalPolicy="never",
                sandboxPolicy=dict(type="readOnly", networkAccess=False))
    return dict(threadId=thread, queuedSubmissionId=row["id"], turn=turn)


def run_turn(server, fixture, root, thread, pending):
    row, ref = pending
    method = "thread/queue/start"
    expected = fixture.request(method, start_params(root, thread, ref), ACTOR)["turn"]
    started = server.request(method, start_params(root, thread, row))["turn"]
    assert started["status"] == expected["status"] == "inProgress", "queue/start status"
    assert expected["clientTurnId"] == ref["id"] and started["clientTurnId"] == row["id"], "queue/start claim"
    opening = server.event("turn/started", thread)["turn"]
    # turn/completed may only carry the last message. Build an independent
    # fixture from live item notifications, never from the pages being tested.
    items = []
    for kind in ("userMessage", "agentMessage"):
        event = server.event("item/completed", thread)
        assert event["turnId"] == started["id"] and event["item"]["type"] == kind, "live item identity"
        items.append(event["item"])
    completed = server.event("turn/completed", thread)["turn"]
    for event in (opening, completed):
        assert event["id"] == started["id"] and event["clientTurnId"] == row["id"], "live turn identity"
    assert completed["status"] == "completed", "turn failed"
    assert items[0]["clientId"] == row["clientUserMessageId"] and items[0]["content"] == row["input"], "live input"
    assert items[1]["text"] == SUMMARY, "loopback answer"
    check_queue(server, fixture, thread)
    return dict(completed, items=items)


def check(exe, root, peer):
    deadline = time.monotonic() + 90
    for folder in ("home", "work", "work/.git"):
        (root / folder).mkdir()
    with native(exe, root, peer, deadline) as server:
        history = NativeHistory(root)
        temporary = server.request("thread/start", dict(settings(root), ephemeral=True))["thread"]
        assert temporary["ephemeral"] is True, "ephemeral thread unexpectedly persistent"
        fixture = NativeQueue(root, history.unmaterialized, {temporary["id"]})
        denied_queue(server, fixture, "thread/queue/list", dict(threadId=temporary["id"], limit=2))
        unavailable(server, history, fixture, root, str(uuid.uuid4()))
        lost = server.request("thread/start", dict(settings(root), historyMode="paginated"))["thread"]["id"]
        history.unmaterialized.add(lost)
        check_queue(server, fixture, lost)
        fresh = server.request("thread/start", dict(settings(root), historyMode="paginated"))["thread"]
        thread = fresh["id"]
        assert thread and thread != lost and fresh["turns"] == [], "fresh thread"
        history.unmaterialized.add(thread)
        unavailable(server, history, fixture, root, thread)
        pending = enqueue(server, fixture, thread, "first offline question")
        # Manual add persists the thread header without creating a turn.
        history.unmaterialized.remove(thread)
        history.turns[thread] = []
        for method in PAGES:
            compare_pages(server, history, thread, method)
    assert peer.responses == 0, "queue auto-started before cold resume"
    with native(exe, root, peer, deadline) as server:
        unavailable(server, NativeHistory(root), NativeQueue(root, set()), root, lost)
        fixture = resume(server, root, thread, [], pending)
        assert peer.responses == 0, "queue auto-started during cold resume"
        first = run_turn(server, fixture, root, thread, pending)
        second = run_turn(server, fixture, root, thread, enqueue(server, fixture, thread, "second offline question"))
        assert first["id"] != second["id"] and first["clientTurnId"] != second["clientTurnId"], "reused identity"
        pending = enqueue(server, fixture, thread, "leave pending")
    with native(exe, root, peer, deadline) as server:
        fixture = resume(server, root, thread, [first, second], pending)
        method = "thread/queue/delete"
        actual = server.request(method, dict(threadId=thread, queuedSubmissionId=pending[0]["id"]))
        ref = fixture.request(method, dict(threadId=thread, queuedSubmissionId=pending[1]["id"]), ACTOR)
        assert actual["deleted"] is ref["deleted"] is True, "queue/delete"
        check_queue(server, fixture, thread)
        metadata(server, thread, "idle")
    assert peer.responses == 2, "unexpected number of synthetic Responses requests"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    exe = args.exe.resolve()
    if not __debug__ or not exe.is_file() or not os.access(exe, os.X_OK):
        sys.exit("FAIL packaged app-server unavailable or Python assertions disabled")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as temporary, loopback() as peer, \
            patch.dict(os.environ, GAMESPROUT_CODEX_QUEUE_MODE="manual"):
        check(exe, Path(temporary), peer)
    print("PASS native history contract, two queued turns, two cold resumes")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        # Fixture assertions can contain entire requests. Emit only our own
        # constant diagnostics, plus a source line for malformed RPC envelopes.
        trace = exc.__traceback__
        while trace.tb_next:
            trace = trace.tb_next
        detail = str(exc) if type(exc) is AssertionError and trace.tb_frame.f_globals is globals() else ""
        sys.exit(f"FAIL {type(exc).__name__} at {Path(trace.tb_frame.f_code.co_filename).name}:{trace.tb_lineno} {detail}")
