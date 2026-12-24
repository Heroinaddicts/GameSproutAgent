"""Exercise packaged guidance, skill injection and disconnects with a loopback-only provider."""
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import sys
import tempfile
import threading

from CheckRealClient import Responses, message
from DesktopFixture import arguments, handle_project, run, ENGINEERING_SKILLS, REA_TOOLS
from ReaInspection import configure_runtime


PHASES = ("first", "reconnected", "restart")
DOTNET_COMMANDS = {"prepare-import", "prepare-observations", "reconstruct", "verify-build", "--export",
                   "reconstruct-set", "verify-set", "bundle", "unknowns", "ledger", "verify"}


def isolation_peer(root):
    """Drive lifecycle races separately from the packaged App Server runs."""
    def send(**fields):
        print(json.dumps(fields), flush=True)

    def notify(status):
        send(method="mcpServer/startupStatus/updated", params=dict(
            threadId="child", name="rea", environmentId=None, status=status, error="private-diagnostic"))

    child = None
    queries = 0
    for raw in sys.stdin.buffer:
        req = json.loads(raw)
        method, params = req["method"], req.get("params", {})
        if method == "mcpServerStatus/list":
            assert params["serverName"] == "rea" and params["detail"] == "toolsAndAuthOnly"
            if params["threadId"] == "parent":
                assert child and handle_project(root, req, send)
                send(method="thread/started", params=dict(thread=child))
                child = None
                continue
            assert params["threadId"] == "child"
            queries += 1
            assert params.get("cursor") == ("next" if queries == 4 else None)
            if queries == 1:
                send(id=req["id"], result=dict(data=[], nextCursor=None))
                notify("ready")
            elif queries == 2:
                notify("failed")
                assert handle_project(root, req, send)  # Late success must not revive the failed inventory.
                notify("cancelled")
                notify("ready")
            elif queries == 3:
                scoped = dict(name="rea", environmentId="unrelated", runtimeStatus="disabled")
                send(id=req["id"], result=dict(data=[scoped], nextCursor="next"))
            else:
                assert queries == 4
                send(id=req["id"], result=dict(data=[dict(name="rea", environmentId=None,
                     runtimeStatus="connected", toolsError=None, tools={n: dict(name=n) for n in REA_TOOLS})],
                     nextCursor=None))
            continue
        if handle_project(root, req, send) or method == "initialized":
            continue
        if method == "initialize":
            assert params["capabilities"]["optOutNotificationMethods"] == ["turn/diff/updated"]
            result = dict(userAgent="status-fixture")
        elif method in {"thread/list", "skills/list"}:
            result = dict(data=[], nextCursor=None)
        elif method == "thread/start":
            assert "dynamicTools" not in params
            assert set(params["config"]["mcp_servers"]["rea"]["enabled_tools"]) == REA_TOOLS
            parent = dict(id="parent", projectId=params["projectId"], cwd=params["cwd"], source="vscode",
                          status=dict(type="idle"), modelProvider=params["modelProvider"])
            child = dict(parent, id="child", parentThreadId="parent", source=dict(subAgent="other"),
                         status=dict(type="active"), canAcceptDirectInput=False)
            result = dict(thread=parent, cwd=params["cwd"], model=params["model"], modelProvider=params["modelProvider"],
                          sandbox=dict(type="readOnly", networkAccess=False), approvalPolicy="on-request",
                          approvalsReviewer="user")
        else:
            raise AssertionError(f"unexpected request in status fixture: {method}")
        send(id=req["id"], result=result)


class SkillResponses(Responses):
    def next_items(self, request, tools):
        peer = self.server
        assert peer.sentinel not in json.dumps(request), "outside resource leaked into input"
        metadata = request["client_metadata"]
        thread, turn = metadata["thread_id"], metadata["turn_id"]
        assert thread and turn
        with peer.lock:
            assert len(peer.seen) < len(PHASES), "extra Responses request"
            phase = PHASES[len(peer.seen)]
            assert all(thread != old_thread and turn != old_turn for old_thread, old_turn in peer.seen)
            peer.seen.append((thread, turn))
        namespaces = {tool["name"]: [entry["name"] for entry in tool["tools"]]
                      for tool in request["tools"] if tool["type"] == "namespace"}
        assert sorted(namespaces["mcp__rea"]) == sorted(REA_TOOLS)
        assert namespaces.get("mcp__fixture") == (None if phase == "restart" else ["echo"])
        assert not any(t.get("name") == "rea_inspect" for t in request["tools"])
        texts = [part["text"].replace("\r\n", "\n") for entry in request["input"]
                 if entry.get("role") == "user" for part in entry["content"]
                 if part.get("type") == "input_text"]
        prompts = [text for text in texts if text.startswith("Check the supplied engineering guidance: ")]
        assert prompts == ["Check the supplied engineering guidance: " + phase], "replayed or wrong user input"
        selected, = [text for text in texts if "<skill>\n<name>dotnet-engineering</name>" in text]
        assert DOTNET_COMMANDS.issubset(selected.split()), f"missing .NET command instructions in {phase}"
        assert peer.body in selected and "</skill>" in selected, "missing packaged skill body"
        if phase == "first":
            assert any("<collaboration_mode>" in part["text"] and "<proposed_plan>" in part["text"]
                       for row in request["input"] if row.get("role") == "developer"
                       for part in row["content"] if part.get("type") == "input_text"), "missing first-turn plan"
            # No reply is sent. The view requests a reconnect only after this
            # exchange is observed, and the old App Server must close its socket.
            self.connection.settimeout(35)
            (peer.root / "in-flight").touch(exist_ok=False)
            try:
                assert not self.connection.recv(1), "unexpected request bytes"
            except (ConnectionResetError, ConnectionAbortedError):
                pass
            peer.closed.set()
            return None
        return [message("msg_" + phase, "skill-ok-" + phase)]


def exercise(args, root, peer):
    env = {}
    configure_runtime(root, env, "official", args.agent)
    project = root / "project"
    project.mkdir()
    sentinel = root / "outside.txt"
    sentinel.write_bytes(b"outside-engineering-fixture")
    profile = root / "profile"
    profile.mkdir()
    model = dict(id="fixture", name="Fixture", baseUrl=f"http://127.0.0.1:{peer.server_port}/v1",
                 model="gpt-5.4", contextWindow=32768)
    (profile / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="utf-8")

    records = []
    for launch in ("first", "restart"):
        env["AGENT_ENGINEERING_PHASE"] = launch
        child = run(args, root, env=env, timeout=75, mcp_fixture=launch == "first")
        line, = [row for row in child.stdout.splitlines() if row.startswith(b"NATIVE_ENGINEERING ")]
        assert sentinel.read_bytes() not in child.stdout + child.stderr
        summary = json.loads(line.partition(b" ")[2])
        expected = 1 if launch == "first" else 0
        assert summary["disconnects"] == summary["reconnects"] == summary["rejected"] == expected
        records.extend(summary["records"])
        assert len(records) == (2 if launch == "first" else 3)
        assert peer.closed.is_set(), "old connection not closed"
        assert peer.seen == [(r["thread"], r["turn"]) for r in records], "unexpected or repeated model turn"
    assert tuple(r["phase"] for r in records) == PHASES
    assert len({r["clientId"] for r in records if r["clientId"]}) == len(PHASES)
    print("Native first submission: packaged skill and plan, distinct message IDs across reconnect and restart")
    for result in records:
        names = set()
        for skill in result["skills"]:
            name = skill["name"]
            if name in ENGINEERING_SKILLS:
                assert name not in names and skill["description"].strip(), name
                file = Path(skill["path"])
                assert file.is_absolute() and file.samefile(args.agent.parent / "AgentSkills" / name / "SKILL.md"), name
                names.add(name)
        assert names == ENGINEERING_SKILLS, names
        status = result["status"]
        assert not status.get("nextCursor")
        active = result["phase"] != "restart"
        assert sorted(s["name"] for s in status["data"]) == (["fixture", "rea"] if active else ["rea"])
        server, = [s for s in status["data"] if s["name"] == "rea"]
        if active:
            fixture, = [s for s in status["data"] if s["name"] == "fixture"]
            assert list(fixture["tools"]) == ["echo"] and fixture["runtimeStatus"] == "connected"
            assert fixture["environmentId"] is None and fixture["toolsError"] is None
            assert result["echo"] == "echo-回环-" + result["phase"]
        else:
            assert "echo" not in result
        assert server["name"] == "rea" and set(server["tools"]) == REA_TOOLS, server.keys()
        assert server["environmentId"] is None and server["runtimeStatus"] == "connected"
        assert server["toolsError"] is None
        observed = result["mcpStatus"]
        assert set(observed) == {"threadId", "status", "tools", "message", "servers"}
        expected = [dict(name="rea", status="ready", tools=observed["tools"])]
        if active:
            expected.insert(0, dict(name="fixture", status="ready", tools=["echo"]))
        assert sorted(observed["servers"], key=lambda s: s["name"]) == expected
        assert observed["threadId"] == result["thread"] and observed["status"] == "ready"
        assert observed["message"].strip() and sorted(observed["tools"]) == sorted(server["tools"])
        assert server["resources"] == []
        assert server["resourceTemplates"] == [], "the scoped frontend must not expose the full REA backend"
        assert result["deniedTool"] and result["deniedResource"]
        search, section = result["search"], result["section"]
        assert search["status"] == "matches" and search["query"] == "managed"
        assert search["content_kind"] == "documentation" and search["total_matches"] > 0
        match, = search["matches"]
        assert section["status"] == "section" and match["content_length"] == section["length"] > 0
        assert section["source"] == search["source"] == "installed_rea_guidance"
        assert section["bundle_sha256"] == search["bundle_sha256"] and len(section["bundle_sha256"]) == 64
        assert all(section[key] == match[key] and section[key] for key in ("guide", "heading"))
        assert result["workflows"] == result["confirmed"] > 0
        assert not list(project.iterdir()) and sentinel.read_bytes() == b"outside-engineering-fixture"
        print(result["phase"], "skills", sorted(names), "MCP", sorted(server["tools"]), "workflows", result["workflows"])

    isolated = root / "status"
    (isolated / "project").mkdir(parents=True)
    (isolated / "profile").mkdir()
    (isolated / "profile/model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="utf-8")
    probe = run(args, isolated, server=__file__, env=dict(env, AGENT_ENGINEERING_PHASE="isolation"))
    assert probe.stdout.splitlines().count(b"ENGINEERING_ISOLATION_OK") == 1
    assert b"private-diagnostic" not in probe.stdout + probe.stderr


def check(args, root):
    source = (args.agent.parent / "AgentSkills/dotnet-engineering/SKILL.md").read_text(encoding="utf-8")
    _, _, body = source.partition("\n---\n")
    assert body.strip(), "missing packaged skill instructions"
    assert DOTNET_COMMANDS.issubset(body.split()), "installed .NET skill lacks preparation instructions"
    with ThreadingHTTPServer(("127.0.0.1", 0), SkillResponses) as peer:
        peer.daemon_threads = False
        peer.root, peer.body = root, body.strip()
        peer.sentinel = "outside-engineering-fixture"
        peer.lock, peer.closed = threading.Lock(), threading.Event()
        peer.workspace, peer.seen, peer.steps, peer.failures = False, [], [], []
        worker = threading.Thread(target=peer.serve_forever)
        worker.start()
        try:
            exercise(args, root, peer)
        finally:
            peer.shutdown()
            worker.join()
            peer.server_close()
            if peer.failures:
                raise peer.failures[0]
    assert len(peer.steps) == 2 and len(peer.seen) == len(PHASES)


if __name__ == "__main__":
    if len(sys.argv) == 1:
        isolation_peer(Path(os.environ["AGENT_FIXTURE_ROOT"]))
        sys.exit(0)
    options = arguments()
    with tempfile.TemporaryDirectory(dir=options.scratch.resolve(), prefix="engineering-") as folder:
        check(options, Path(folder))
