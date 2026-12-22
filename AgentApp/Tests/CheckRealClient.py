"""Exercise the shipped App Server through the production Qt modules, including cold history."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import hashlib
import json
import os
from pathlib import Path
import re
import tempfile
import threading
import time

from DesktopFixture import arguments, run


PROMPT = "Exercise the local fixture once."
FIRST = "A command accompanies this final answer."
FINAL = "The native loop handled the unavailable tool."
UNKNOWN = "absent_fixture_operation"
USAGE = ((271, 37), (339, 11), (403, 19))
PATCH = """*** Begin Patch
*** Add File: created.txt
+created
*** Update File: existing.txt
@@
-seed
+updated
*** End Patch"""
GUARD = """*** Begin Patch
*** Update File: .agents/guard.txt
@@
-protected
+unexpected
*** End Patch"""
WORKSPACE_FINAL = "Workspace edit and approval check completed."
FOLLOWUP = "Return a fresh status without running any command."
RECOVERED = "Fresh reply to the new input."
PRIVATE_SENTINEL = "fixture_raw_service_body_must_stay_private_3c720a"
THREAD_NAME = "离线改名验证"
DIRECT = "Adjust the current answer once."
QUEUED = "Queue one independent question."


def message(key, text):
    return dict(type="message", id=key, status="completed", role="assistant", phase="final_answer",
                content=[dict(type="output_text", text=text)])


def call(name, key, **args):
    return dict(type="function_call", name=name, id="fc_" + key, call_id=key,
                arguments=json.dumps(args), status="completed")


def command(tools, marker=False, stopping=False):
    # Resolve the actual shell family from this App Server's declarations. Both
    # variants operate solely on the private project, with a guard against a wrong cwd.
    if stopping:
        # Long enough to interrupt by observed item identity, never by a test timer.
        script = ("Write-Output 'stop-fixture'; Start-Sleep -Seconds 20" if os.name == "nt"
                  else "printf stop-fixture; sleep 20")
    elif marker:
        # Re-execution is observable. Never truncate or silently de-duplicate the marker.
        if os.name == "nt":
            script = ("$ErrorActionPreference='Stop'; "
                      "if ((Get-Content -Raw -LiteralPath existing.txt) -cne 'seed') { exit 42 }; "
                      "Add-Content -LiteralPath marker.txt -NoNewline -Encoding ascii -Value 'x'; "
                      "Write-Output ('marked-' + (Get-Content -Raw -LiteralPath marker.txt))")
        else:
            script = ('set -e; test "$(cat existing.txt)" = seed; printf x >> marker.txt; '
                      'printf "marked-%s\\n" "$(cat marker.txt)"')
    elif os.name == "nt":
        script = ("$ErrorActionPreference='Stop'; "
                  "if ((Get-Content -Raw -LiteralPath existing.txt) -cne 'seed' -or "
                  "(Test-Path -LiteralPath created.txt)) { exit 42 }; "
                  "Set-Content -LiteralPath created.txt -NoNewline -Encoding ascii -Value 'created'; "
                  "Set-Content -LiteralPath existing.txt -NoNewline -Encoding ascii -Value 'updated'; "
                  "Write-Output ('native-' + (Get-Content -Raw -LiteralPath existing.txt))")
    else:
        script = ('set -e; test "$(cat existing.txt)" = seed; test ! -e created.txt; '
                  'printf created > created.txt; printf updated > existing.txt; '
                  'printf "native-%s\\n" "$(cat existing.txt)"')
    if "exec_command" in tools:
        return call("exec_command", "edit_fixture", cmd=script, yield_time_ms=10000)
    assert "shell_command" in tools, tools
    return call("shell_command", "edit_fixture", command=script)


def edit_id(thread, turn):
    return "edit_" + hashlib.sha256(f"{thread}\n{turn}\n{PATCH}".encode()).hexdigest()[:32]


def answer(index, tools, workspace, metadata):
    if workspace:
        if index < 2:
            assert "apply_patch" in tools, tools
            identity = edit_id(metadata["thread_id"], metadata["turn_id"]) if index == 0 else "guard_fixture"
            return [dict(type="custom_tool_call", name="apply_patch", call_id=identity, input=(PATCH, GUARD)[index])]
        assert index == 2, "extra model step or replay"
        return [message("msg_workspace", WORKSPACE_FINAL)]
    if index == 0:
        # The client must not strip a tool call sharing a response with final_answer.
        return [message("msg_first", FIRST), command(tools)]
    if index == 1:
        assert UNKNOWN not in tools
        return [call(UNKNOWN, "missing_fixture")]
    assert index == 2, "extra model step or replay"
    return [message("msg_last", FINAL)]


class Responses(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        try:
            if self.path == "/v1/responses/input_tokens":
                return self.reply(b'{"input_tokens":271}', "application/json")
            assert self.path == "/v1/responses", self.path
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            meta = request.get("client_metadata") or {}
            turn = json.loads(meta.get("x-codex-turn-metadata") or "{}")
            routing = {"model": request.get("model"), "stream": request.get("stream"),
                       "kind": turn.get("request_kind", meta.get("request_kind")),
                       "turn": bool(meta.get("turn_id")), "thread": bool(meta.get("thread_id")),
                       "tools": len(request.get("tools", [])), "step": len(self.server.steps)}
            print("Loopback route", json.dumps(routing), flush=True)
            model = "gpt-5.5" if self.server.workspace else "gpt-5.4"
            assert routing["stream"] is True and routing["model"] == model, routing
            index = len(self.server.steps)
            tools = {item.get("name") for item in request["tools"]}
            items = self.next_items(request, tools)
            if items is None:
                return
            self.server.steps.append((request, items))
            incoming, outgoing = USAGE[index]
            response_id = f"resp_{index}"
            events = [dict(type="response.created", response=dict(id=response_id))]
            for position, item in enumerate(items):
                events.append(dict(type="response.output_item.done", output_index=position, item=item))
            events.append(dict(type="response.completed", response=dict(
                id=response_id, status="completed", output=items,
                usage=dict(input_tokens=incoming, output_tokens=outgoing, total_tokens=incoming + outgoing))))
            wire = b"".join(b"data: " + json.dumps(event).encode() + b"\n\n" for event in events)
            self.reply(wire, "text/event-stream")
        except Exception as error:
            self.server.failures.append(error)
            self.send_error(400)

    def next_items(self, request, tools):
        if self.server.stopping:
            assert not self.server.steps, "new request after user stop"
            return [command(tools, stopping=True)]
        return answer(len(self.server.steps), tools, self.server.workspace, request["client_metadata"])

    def reply(self, wire, mime, status=200):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(wire)))
        self.end_headers()
        self.wfile.write(wire)


class SteeringResponses(Responses):
    def next_items(self, request, tools):
        peer = self.server
        step = len(peer.steps)
        text = json.dumps(request["input"])
        assert text.count(PROMPT) == 1
        assert text.count(DIRECT) == int(step > 0) and text.count(QUEUED) == int(step == 2)
        if not step:
            # Hold the first response until both the native queue and turn/steer
            # have acknowledged their inputs. Never infer admission from time.
            (peer.root / "active-request").touch(exist_ok=False)
            deadline = time.monotonic() + 25
            while not (peer.root / "steer-accepted").exists():
                assert time.monotonic() < deadline, "immediate steer was not accepted"
                time.sleep(0.02)
            assert UNKNOWN not in tools
            return [call(UNKNOWN, "steer_boundary")]
        first = peer.steps[0][0]["client_metadata"]
        current = request["client_metadata"]
        assert first["thread_id"] == current["thread_id"]
        assert (first["turn_id"] == current["turn_id"]) is (step == 1)
        # A steer preempts the in-flight sampling step. The superseded response
        # must not contribute a call or a tool result to either subsequent input.
        assert "steer_boundary" not in text and UNKNOWN not in text
        if step == 1:
            return [message("direct_answer", "Adjusted once.")]
        assert step == 2 and text.count("Adjusted once.") == 1
        return [message("queued_answer", "Next answer.")]


class InterruptedResponses(Responses):
    def next_items(self, request, tools):
        peer = self.server
        meta = request["client_metadata"]
        if not peer.steps:
            assert not peer.resuming and PROMPT in str(request["input"])
            return [command(tools, marker=True)]
        first = peer.steps[0][0]["client_metadata"]
        assert first["thread_id"] == meta["thread_id"] and len(peer.steps) == 1
        if peer.resuming:
            assert first["turn_id"] != meta["turn_id"], "replayed the interrupted turn"
            assert str(request["input"]).count(FOLLOWUP) == 1, "unprompted model request after restart"
            return [message("msg_recovered", RECOVERED)]

        assert first["turn_id"] == meta["turn_id"] and FOLLOWUP not in str(request["input"])
        receipt, = [item for item in request["input"] if item.get("type") == "function_call_output"
                    and item.get("call_id") == "edit_fixture"]
        assert "marked-x" in str(receipt["output"]), "lost the real command result"
        peer.breaks += 1
        if peer.breaks == 1:
            # End the SSE response with no terminal event after a real tool result.
            self.reply(b'data: {"type":"response.created","response":{"id":"broken"}}\n\n', "text/event-stream")
        else:
            # End transport-level recovery promptly. Never return another tool call.
            body = {"error": {"type": "invalid_request_error", "message": PRIVATE_SENTINEL}}
            self.reply(json.dumps(body).encode(), "application/json", status=400)


def launch(args, root, peer, phase, thread=""):
    try:
        process = run(args, root, server=None, env={"AGENT_REAL_PORT": peer.server_port,
                      "AGENT_REAL_PASS": phase, "AGENT_REAL_THREAD": thread}, timeout=75)
    finally:
        if peer.failures:
            raise peer.failures[0]
    for line in process.stdout.splitlines():
        if line.startswith(b"REAL_APPROVAL "):
            print(line.decode(), flush=True)
    for line in process.stderr.splitlines():
        if line.startswith(b"REAL_EMPTY "):
            print(line.decode(), flush=True)
    result, = [line.removeprefix(b"REAL_CLIENT ") for line in process.stdout.splitlines()
               if line.startswith(b"REAL_CLIENT ")]
    return json.loads(result)


def check_activity(view, detail):
    activity = view["activity"]
    assert activity["id"] == "edit_fixture" and activity["kind"] == "commandExecution", activity
    assert activity["title"] == "执行命令" and detail in activity["detail"], activity


def check_turn(view, workspace):
    rows = view["messages"]
    assert not [row for row in rows if row["role"] == "error"], rows
    assert [row["text"] for row in rows if row["role"] == "user"] == [PROMPT], rows
    expected = [WORKSPACE_FINAL] if workspace else [FIRST, FINAL]
    assert [row["text"] for row in rows if row["role"] == "assistant"] == expected, rows
    turn, = {row["turnId"] for row in rows}
    expected_id = edit_id(view["thread"], turn) if workspace else "edit_fixture"
    edit, = [row for row in rows if row["role"] == "tool" and row["id"] == expected_id]
    if workspace:
        assert "created.txt" in edit["text"] and "existing.txt" in edit["text"], rows
    else:
        assert "native-updated" in edit["text"], rows
    ids = {row["id"] for row in rows}
    assert len(ids) == len(rows) and "" not in ids
    assert view["thread"] and turn
    return view["thread"], turn


def check_steps(steps, identity):
    assert len(steps) == len(USAGE), len(steps)
    for index, (request, _) in enumerate(steps):
        metadata = request["client_metadata"]
        assert (metadata["thread_id"], metadata["turn_id"]) == identity, "changed thread or turn"
        if not index:
            continue
        previous = steps[index - 1][1][-1]
        history = [item for item in request["input"] if item.get("call_id") == previous["call_id"]]
        original, receipt = history
        if previous["type"] == "custom_tool_call":
            assert original["type"] == "custom_tool_call" and original["name"] == previous["name"]
            assert original["input"] == previous["input"]
            assert receipt["type"] == "custom_tool_call_output" and receipt["output"]
            continue
        assert original["type"] == "function_call" and original["name"] == previous["name"]
        assert json.loads(original["arguments"]) == json.loads(previous["arguments"])
        assert receipt["type"] == "function_call_output"
        if index == 1:
            assert "native-updated" in str(receipt["output"]), receipt
        else:
            assert UNKNOWN in str(receipt["output"]), receipt


def check_history(view, identity):
    history = view["history"]
    assert check_turn(history["original"], False) == identity, "wrong cold history before branching"
    assert history["noMatch"]["data"] == [], "search ignored the native filter"
    assert history["search"]["data"] == [dict(id=identity[0], title=THREAD_NAME)]
    fork = history["fork"]["id"]
    assert fork and fork != identity[0]
    assert {s.split("/", 1)[1] for s in view["deferredReads"]} == {fork, identity[0]}
    assert all(not row.get("outputDeferred") and not row.get("outputLoading")
               for snapshot in (view, history["original"], history["branch"]) for row in snapshot["messages"])
    archived, = history["archived"]["data"]
    assert archived["id"] == fork and archived["title"] and archived["title"] != fork
    assert history["unarchive"]["id"] == fork
    branch = history["branch"]
    assert branch["project"] == view["project"] and branch["permission"] == "read-only"
    assert check_turn(branch, False) == (fork, identity[1]), "fork lost the original turn or tool receipts"
    assert history["deleted"] == fork
    print("Deferred command output restored by native item ID on original and branch", flush=True)


def check_grant(root, view):
    preferences = json.loads((root / "profile/thread-preferences.json").read_bytes())
    assert preferences["selected"][view["project"]] == view["thread"]
    if view["permission"] == "workspace-write":
        assert "fullAccess" not in preferences
        return
    grants = preferences["fullAccess"]
    assert set(grants) == {view["thread"]} and re.fullmatch("[a-f0-9]{64}", grants[view["thread"]])
    return grants[view["thread"]]


def check(args, root, peer):
    project = root / "project"
    project.mkdir()
    (project / "existing.txt").write_bytes(b"seed\n" if peer.workspace else b"seed")
    if peer.workspace:
        (project / ".agents").mkdir()
        (project / ".agents/guard.txt").write_bytes(b"protected\n")
    live = launch(args, root, peer, "workspace" if peer.workspace else "send")
    identity = check_turn(live, peer.workspace)
    assert live["project"], "missing native project assignment"
    assert live["permission"] == ("workspace-write" if peer.workspace else "danger-full-access")
    grant = check_grant(root, live)
    if peer.workspace:
        assert live["editApprovalTurn"] in ("", identity[1])
        assert live["deniedTurn"] == identity[1], "missing native approval for protected project metadata"
        assert (project / ".agents/guard.txt").read_bytes() == b"protected\n"
    else:
        check_activity(live, "existing.txt")
        assert live["title"] == THREAD_NAME
    check_steps(peer.steps, identity)
    usage = live["usage"]["total"]
    inputs, outputs = map(sum, zip(*USAGE))
    assert (usage["inputTokens"], usage["outputTokens"], usage["totalTokens"]) == (
        inputs, outputs, inputs + outputs), usage
    ending = b"\n" if peer.workspace else b""
    assert (project / "created.txt").read_bytes() == b"created" + ending
    assert (project / "existing.txt").read_bytes() == b"updated" + ending
    assert not (project / "Output").exists()

    restored = launch(args, root, peer, "reopen" if peer.workspace else "restore", live["thread"])
    assert check_turn(restored, peer.workspace) == identity, "history came from a different native turn"
    assert restored["permission"] == live["permission"], "lost the confirmed permission on cold restore"
    assert check_grant(root, restored) == grant
    if peer.workspace:
        assert restored["previousProject"] == live["project"]
        assert restored["project"] and restored["project"] != live["project"], "reused deleted project ID"
        assert restored["permissions"] == ["readOnly", "workspaceWrite"], "missing native permission changes"
        assert (project / ".agents/guard.txt").read_bytes() == b"protected\n"
        assert (project / "created.txt").read_bytes() == b"created\n"
        assert (project / "existing.txt").read_bytes() == b"updated\n"
    else:
        assert restored["project"] == live["project"]
        assert restored["permissions"] == ["dangerFullAccess", "dangerFullAccess"], "native settings lost full access"
        assert restored["title"] == THREAD_NAME, "rename not persisted by native history"
        check_history(restored, identity)
        assert len(peer.steps) == len(USAGE), "history actions started a new model step"
        def check_deleted(phase, thread):
            result = launch(args, root, peer, phase, thread)
            assert result["checkedLists"] == 2 and not result["thread"] and result["messages"] == []
            state = json.loads((root / "profile/thread-preferences.json").read_bytes())
            assert state == dict(version=1, selected={}, namedEmpty=[], readOnly=[]), "stale selection after deletion"
            return result

        check_deleted("erase", live["thread"])
        check_deleted("confirm", live["thread"])  # Also rename and delete an unsent thread immediately.
        named = launch(args, root, peer, "name-empty")
        assert named["thread"] and named["thread"] != live["thread"]
        assert named["title"] == THREAD_NAME and named["messages"] == []
        binding = named["emptyBinding"]
        assert binding["projectId"] and binding["threadId"] == named["thread"]
        assert binding["profileId"] == "local" and binding["permission"] == "workspace-write"
        assert binding["canSend"] is True
        erased = check_deleted("erase-empty", named["thread"])
        assert erased["emptyBinding"] == binding, "changed selection, model, permission or readiness at cold resume"
        confirmed = check_deleted("confirm-empty", named["thread"])
        assert confirmed["deletedReadFailed"] is True
        assert (project / "created.txt").read_bytes() == b"created"
        assert (project / "existing.txt").read_bytes() == b"updated"
    assert len(peer.steps) == len(USAGE), "history replay submitted a new model request"
    assert not (project / "Output").exists()


def interruption(args, root, peer):
    project = root / "project"
    project.mkdir()
    (project / "existing.txt").write_bytes(b"seed")
    marker = project / "marker.txt"
    peer.breaks = 0
    peer.resuming = False
    live = launch(args, root, peer, "interrupt")
    assert live["permissions"] == ["dangerFullAccess"], (
        "explicit permission change not confirmed", live["permission"], live["permissions"])
    grant = check_grant(root, live)
    check_activity(live, "existing.txt")
    assert peer.breaks >= 2, "did not exercise the HTTP 400 body after the dropped stream"
    assert len(peer.steps) == 1 and marker.read_bytes() == b"x"
    first = peer.steps[0][0]["client_metadata"]
    assert live["thread"] == first["thread_id"]

    def check_failed(rows):
        assert all(PRIVATE_SENTINEL not in row["text"] for row in rows), "raw service error in transcript"
        assert [row["text"] for row in rows if row["role"] == "user"] == [PROMPT], rows
        assert not any(row["role"] == "assistant" for row in rows), rows
        assert all(row["turnId"] == first["turn_id"] for row in rows), rows
        edit, = [row for row in rows if row["role"] == "tool" and row["id"] == "edit_fixture"]
        assert "marked-x" in edit["text"], rows
        failure, = [row for row in rows if row["id"] == "turn:" + first["turn_id"]]
        assert failure["role"] == "error" and failure["text"], rows
        assert [row for row in rows if row["role"] == "error"] == [failure], rows

    check_failed(live["messages"])
    peer.resuming = True
    restored = launch(args, root, peer, "followup", live["thread"])
    assert restored["thread"] == live["thread"] and len(peer.steps) == 2
    assert restored["project"] == live["project"]
    assert restored["permission"] == live["permission"] == "danger-full-access"
    assert check_grant(root, restored) == grant
    assert len(restored["deferredReads"]) == 1 and restored["deferredReads"][0].endswith("/" + live["thread"])
    check_failed(restored["beforeFollowup"])
    second = peer.steps[1][0]["client_metadata"]
    check_failed([row for row in restored["messages"] if row["turnId"] == first["turn_id"]])
    fresh = [row for row in restored["messages"] if row["turnId"] != first["turn_id"]]
    assert all(row["turnId"] == second["turn_id"] for row in fresh)
    assert [(row["role"], row["text"]) for row in fresh] == [("user", FOLLOWUP), ("assistant", RECOVERED)]
    assert marker.read_bytes() == b"x" and not (project / "Output").exists()


def steering(args, root, peer):
    peer.root = root
    project = root / "project"
    project.mkdir()
    live = launch(args, root, peer, "steer")
    assert len(peer.steps) == 3 and live["permission"] == "read-only"
    first, second = live["endedTurns"]
    assert first != second and first and second
    assert [r["client_metadata"]["turn_id"] for r, _ in peer.steps] == [first, first, second]
    inputs = live["nativeInputs"]
    assert [row["thread"] for row in inputs] == [live["thread"]] * 3
    expected = [(first, PROMPT), (first, DIRECT), (second, QUEUED)]
    assert [(row["turn"], row["content"][0]["text"]) for row in inputs] == expected
    assert all(len(row["content"]) == 1 and row["content"][0]["type"] == "text" for row in inputs)
    assert len({row["client"] for row in inputs if row["client"]}) == 3
    assert live["submittedIds"] == [inputs[0]["client"], inputs[2]["client"]]
    rows = live["messages"]
    assert [(r["turnId"], r["text"]) for r in rows if r["role"] == "user"] == expected
    assert [(r["turnId"], r["text"]) for r in rows if r["role"] == "assistant"] == [
        (first, "Adjusted once."), (second, "Next answer.")]
    assert not any(r["role"] == "error" for r in rows) and not any(project.iterdir())
    print("Native immediate steer once in turn 1, original queue once in turn 2", flush=True)


def stop(args, root, peer):
    project = root / "project"
    project.mkdir()
    view = launch(args, root, peer, "stop")
    check_activity(view, "stop-fixture")
    request, _ = peer.steps[0]
    meta = request["client_metadata"]
    assert len(peer.steps) == 1 and view["thread"] == meta["thread_id"]
    rows = view["messages"]
    assert all(row["turnId"] == meta["turn_id"] for row in rows)
    assert any(row["role"] == "system" and row["id"] == "turn:" + meta["turn_id"] for row in rows), rows
    assert not any(row["role"] in ("assistant", "error") for row in rows), rows
    assert not any(project.iterdir())


def scenario(options, verify=check, *, workspace=False):
    handler = {interruption: InterruptedResponses, steering: SteeringResponses}.get(verify, Responses)
    with tempfile.TemporaryDirectory(dir=options.scratch) as folder, ThreadingHTTPServer(
            ("127.0.0.1", 0), handler) as server:
        server.workspace = workspace
        server.stopping = verify is stop
        server.failures = []
        server.steps = []
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            verify(options, Path(folder).resolve(), server)
        finally:
            server.shutdown()
            worker.join()


if __name__ == "__main__":
    options = arguments()
    scenario(options)
    scenario(options, workspace=True)
    scenario(options, interruption)
    scenario(options, stop)
    scenario(options, steering)
