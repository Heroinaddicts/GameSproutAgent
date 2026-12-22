"""Compare the packaged App Server’s live events with its own persisted turns and items."""
import argparse
from contextlib import contextmanager
from copy import deepcopy
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time
import uuid

from NativeAppServerTests import environment as native_environment

PAGES = ("thread/turns/list", "thread/items/list")
MODEL = "history-contract"
SUMMARY = "offline history response"


class Responses(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == "/v1/responses"
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert request["model"] == MODEL and request["input"] and request["stream"]
        self.server.responses += 1
        index = self.server.responses
        item = dict(type="message", role="assistant", id=f"msg_{index}", status="completed",
                    content=[dict(type="output_text", text=SUMMARY)])
        events = [dict(type="response.created", response=dict(id=f"resp_{index}")),
                  dict(type="response.output_item.done", output_index=0, item=item),
                  dict(type="response.completed", response=dict(id=f"resp_{index}", status="completed",
                       output=[item], usage=dict(input_tokens=300, output_tokens=5, total_tokens=305)))]
        wire = b"".join(b"data: " + json.dumps(e).encode() + b"\n\n" for e in events)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)


@contextmanager
def loopback():
    with ThreadingHTTPServer(("127.0.0.1", 0), Responses) as peer:
        peer.handle_error = lambda *_: setattr(peer, "failed", True)
        peer.failed = False
        peer.responses = 0
        worker = threading.Thread(target=peer.serve_forever, daemon=True)
        worker.start()
        try:
            yield peer
        finally:
            peer.shutdown()
            worker.join()
        assert not peer.failed, "loopback fixture failed"


def environment(root):
    env = native_environment(root / "home")
    env.update(GAMESPROUT_CODEX_QUEUE_MODE="manual", GIT_CEILING_DIRECTORIES=str(root),
               XDG_DATA_HOME=str(root), XDG_CONFIG_HOME=str(root), XDG_CACHE_HOME=str(root))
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
    # own last item. Each page is checked against a live native notification.
    params = dict(threadId=thread, limit=1, sortDirection="asc")
    if method == PAGES[0]:
        params.update(sortDirection="desc", itemsView="notLoaded")
    elif turn:
        params.update(turnId=turn)
    return params


def unavailable(server, root, thread, *, loaded=False):
    # RPC errors must never be interpreted as a successful empty history.
    unloaded = dict(code=-32600, message=f"thread not loaded: {thread}")
    turns_error = unloaded
    if loaded:
        metadata(server, thread, "idle")
        check_queue(server, thread)
        turns_error = dict(code=-32600, message=f"thread {thread} is not materialized yet; "
                           "thread/turns/list is unavailable before first user message")
    else:
        server.request("thread/read", dict(threadId=thread, includeTurns=False), unloaded)
        server.request("thread/queue/list", dict(threadId=thread, limit=2),
                       dict(code=-32603, message="failed to read thread: invalid thread-store request: "
                            f"no rollout found for thread id {thread}"))
    server.request(PAGES[0], page_params(thread, PAGES[0]), turns_error)
    server.request(PAGES[1], page_params(thread, PAGES[1]),
                   dict(code=-32601, message="thread/items/list is not supported yet"))
    server.request("thread/resume", dict(settings(root), threadId=thread, excludeTurns=True),
                   dict(code=-32600, message=f"no rollout found for thread id {thread}"))


def compare_pages(server, turns, thread, method, turn=None, initial=None):
    params = page_params(thread, method, turn)
    if method == PAGES[0]:
        expected = [dict(row, items=[], itemsView="notLoaded") for row in reversed(turns)]
    else:
        expected = [dict(turnId=row["id"], item=item) for row in turns if turn is None or turn == row["id"]
                    for item in row["items"]]
    seen = set()
    for index in range(max(1, len(expected))):
        page = server.request(method, params)
        if initial is not None and index == 0:
            if turns:
                assert page["itemsRevision"]
            else:
                assert page["itemsRevision"] is None
            assert all(row["metadata"] is None for row in page["data"])
            assert initial == dict(data=[{k: v for k, v in row.items() if k != "metadata"}
                                         for row in page["data"]],
                                   nextCursor=page["nextCursor"], backwardsCursor=page["backwardsCursor"])
            page = initial  # Follow the exact cursor supplied by resume.
        rows = page["data"]
        assert isinstance(rows, list) and len(rows) == int(bool(expected)), method + " page size"
        if rows:
            row, ref = rows[0], expected[index]
            if method == PAGES[0]:
                for key in ("id", "clientTurnId", "itemsView", "items", "status"):
                    assert row[key] == ref[key], method + " header " + key
            else:
                assert row["turnId"] == ref["turnId"], method + " item owner"
                for key in ("startedAtMs", "completedAtMs"):
                    assert row[key] is None or type(row[key]) is int, method + " timing"
                assert row["item"] == ref["item"], method + " item differs from live notification"
        cursor = page["nextCursor"]
        assert (cursor is None) == (index+1 >= len(expected)), method + " cursor boundary"
        if cursor is not None:
            assert isinstance(cursor, str) and cursor and cursor not in seen, method + " cursor cycle"
            seen.add(cursor)
            params["cursor"] = cursor


def resume(server, root, thread, turns, pending):
    metadata(server, thread, "notLoaded")
    compare_pages(server, turns, thread, PAGES[0])
    if turns:
        compare_pages(server, turns, thread, PAGES[1], turns[0]["id"])
    check_queue(server, thread, pending)
    server.request("thread/queue/start", start_params(root, thread, pending),
                   dict(code=-32600, message="resume the thread before starting a queued message"))
    initial = page_params(thread, PAGES[0])
    del initial["threadId"]
    params = dict(settings(root), threadId=thread, excludeTurns=True, initialTurnsPage=initial)
    response = server.request("thread/resume", params)
    assert response["approvalsReviewer"] == "user", "resume reviewer"
    assert response["modelProvider"] == "gamesprout" and response["model"] == MODEL, "unexpected model route"
    restored = response["thread"]
    assert restored["id"] == thread and restored["turns"] == [], "resume hydration"
    assert restored["status"]["type"] == "idle", "resume status"
    for method in PAGES:
        compare_pages(server, turns, thread, method, initial=response["initialTurnsPage"] if method == PAGES[0] else None)
    for turn in turns:
        compare_pages(server, turns, thread, PAGES[1], turn["id"])
    check_queue(server, thread, pending)


def check_queue(server, thread, pending=None):
    page = server.request("thread/queue/list", dict(threadId=thread, limit=2))
    assert page["manualStart"] is True and page["nextCursor"] is None, "manual queue capability"
    assert page["data"] == ([pending] if pending else []), "queue identity or content changed"


def enqueue(server, thread, text):
    check_queue(server, thread)
    key = str(uuid.uuid4())
    params = dict(threadId=thread, input=[dict(type="text", text=text)], clientUserMessageId=key)
    row = server.request("thread/queue/add", params)["queuedSubmission"]
    assert isinstance(row["id"], str) and row["id"].strip(), "missing queued submission"
    normalized = deepcopy(row)
    if normalized["input"][0].get("text_elements") == []:
        del normalized["input"][0]["text_elements"]
    assert normalized == dict(id=row["id"], input=params["input"], clientUserMessageId=key,
                              responsesapiClientMetadata=None), "queue/add changed the input"
    check_queue(server, thread, row)
    return row


def start_params(root, thread, row):
    turn = dict(threadId=thread, input=[], clientUserMessageId=row["clientUserMessageId"],
                cwd=str(root / "work"), model=MODEL, approvalPolicy="never",
                sandboxPolicy=dict(type="readOnly", networkAccess=False))
    return dict(threadId=thread, queuedSubmissionId=row["id"], turn=turn)


def run_turn(server, root, thread, row):
    started = server.request("thread/queue/start", start_params(root, thread, row))["turn"]
    assert started["status"] == "inProgress", "queue/start status"
    assert started["clientTurnId"] == row["id"], "queue/start claim"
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
    check_queue(server, thread)
    return dict(completed, items=items)


def check(exe, root, peer):
    deadline = time.monotonic() + 90
    for folder in ("home", "work", "work/.git"):
        (root / folder).mkdir()
    with native(exe, root, peer, deadline) as server:
        temporary = server.request("thread/start", dict(settings(root), ephemeral=True))["thread"]
        assert temporary["ephemeral"] is True, "ephemeral thread unexpectedly persistent"
        server.request("thread/queue/list", dict(threadId=temporary["id"], limit=2),
                       dict(code=-32600, message=f"ephemeral thread does not support queued submissions: {temporary['id']}"))
        unavailable(server, root, str(uuid.uuid4()))
        lost = server.request("thread/start", dict(settings(root), historyMode="paginated"))["thread"]["id"]
        check_queue(server, lost)
        response = server.request("thread/start", dict(settings(root), historyMode="paginated"))
        assert response["approvalsReviewer"] == "user", "new thread reviewer"
        fresh = response["thread"]
        thread = fresh["id"]
        assert thread and thread != lost and fresh["turns"] == [], "fresh thread"
        unavailable(server, root, thread, loaded=True)
        pending = enqueue(server, thread, "first offline question")
        # Manual add persists the thread header without creating a turn.
        for method in PAGES:
            compare_pages(server, [], thread, method)
    assert peer.responses == 0, "queue auto-started before cold resume"
    with native(exe, root, peer, deadline) as server:
        unavailable(server, root, lost)
        resume(server, root, thread, [], pending)
        assert peer.responses == 0, "queue auto-started during cold resume"
        first = run_turn(server, root, thread, pending)
        second = run_turn(server, root, thread, enqueue(server, thread, "second offline question"))
        assert first["id"] != second["id"] and first["clientTurnId"] != second["clientTurnId"], "reused identity"
        pending = enqueue(server, thread, "leave pending")
    with native(exe, root, peer, deadline) as server:
        resume(server, root, thread, [first, second], pending)
        method = "thread/queue/delete"
        actual = server.request(method, dict(threadId=thread, queuedSubmissionId=pending["id"]))
        assert actual["deleted"] is True, "queue/delete"
        check_queue(server, thread)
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
    with tempfile.TemporaryDirectory(dir=args.scratch.resolve()) as temporary, loopback() as peer:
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
