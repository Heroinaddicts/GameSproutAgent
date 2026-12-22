"""Exercise the real desktop REA plugin using a private stdio App Server peer."""
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time
import traceback

from DesktopFixture import GUIDANCE_TOOLS, arguments, handle_project, project_id, run
import ReaInspection


THREAD, TURN = "rea-thread", "rea-turn"
# Whole-host limits in seconds. The official run also checks invalid formats,
# changed inputs, directories and pagination in addition to the 64 operations.
HOST_SECONDS = {"offline": 110, "runtime": 110, "official": 64 * 5 + 80,
                "collections": 200, "managed": 110, "managed-project": 110}


def send(**message):
    print(json.dumps(message), flush=True)


def failure_code(result):
    """Never include the submitted project, diagnostic message or receipt in an assertion."""
    try:
        code = json.loads(result["errorMessage"])["code"]
    except (KeyError, TypeError, ValueError):
        return None
    return code if isinstance(code, str) and re.fullmatch(r"[A-Z][A-Z0-9_]{0,63}", code) else None


def check_guidance(params, suite, root):
    config = params["config"]
    if suite == "offline":
        assert "mcp_servers" not in config
        return
    servers = config["mcp_servers"]
    assert set(servers) == {"rea"}
    server = servers["rea"]
    assert set(server["enabled_tools"]) == GUIDANCE_TOOLS and len(server["enabled_tools"]) == len(GUIDANCE_TOOLS)
    assert server["enabled"] is True and server["env_vars"] == []
    package, node = Path(server["cwd"]), Path(server["command"])
    assert package.is_absolute() and package.is_dir() and not package.is_relative_to(root / "p")
    assert package.parts[-2:] == ("node_modules", "rea-agents")
    assert node.is_absolute() and node.stem == "node" and node.parent.samefile(package.parents[1])
    options = server["args"]
    assert options[-1] == "mcp" and Path(options[-2]).samefile(package / "scripts/rea.mjs")
    assert {"--permission", "--no-addons", "--no-global-search-paths",
            "--disallow-code-generation-from-strings"} <= set(options)
    assert [s for s in options if s.startswith("--allow-")] == ["--allow-fs-read=" + str(package)]
    assert Path(server["env"]["PATH"]).samefile(node.parent)
    assert all(Path(server["env"][key]).parent == package
               for key in ("HOME", "TMP", "TEMP", "USERPROFILE", "APPDATA", "LOCALAPPDATA"))


def incoming(root, threads, suite, queried, mark):
    # A list refresh can arrive while the peer awaits a tool reply or child metadata.
    for raw in sys.stdin.buffer:
        message = json.loads(raw)
        method = message.get("method")
        # Record only known RPC names. All transports and the host driver
        # keep stdout reserved for the protocol.
        if method in ("initialize", "initialized", "project/list", "project/create", "project/import",
                      "config/read", "modelProvider/list", "config/batchWrite", "modelProvider/default/set",
                      "thread/list", "thread/start", "thread/queue/list", "thread/queue/add", "mcpServerStatus/list"):
            mark(method)
        if message.get("method") == "mcpServerStatus/list":
            assert suite != "offline", "REA status queried without a configured server"
            key = message["params"]["threadId"]
            assert key == THREAD or any(row["id"] == key for row in threads)
            queried.add(key)
        if handle_project(root, message, send):
            continue
        if message.get("method") != "thread/list":
            yield message
            continue
        params = message["params"]
        ancestor = params.get("ancestorThreadId")
        if ancestor is not None:
            assert not any(params.get(key) for key in ("cwd", "sourceKinds", "modelProviders")), params
            rows = [row for row in threads if row.get("parentThreadId") == ancestor]
        else:
            # The import preview must not rediscover an already assigned root.
            rows = [row for row in threads if not row.get("parentThreadId")
                    and row["projectId"] == params.get("projectId")]
        send(id=message["id"], result={"data": rows, "nextCursor": None})


def check_retained_sessions(root, call):
    args = dict(view="inspect_analysis_view", path="Service/inspect_managed_members.bin",
                query="methods:Step", limit=1)
    second = dict(args, offset=1)
    child = dict(thread="child", turn="child-turn")
    child_page = call("child-method", args, **child)
    root_page = call("root-method", second)
    assert child_page["next_offset"] == root_page["offset"] == 1
    assert child_page["sha256"] == root_page["sha256"] and child_page["items"] != root_page["items"]
    for page in (child_page, root_page):
        assert page["evidence_reused"] is False and page["cache_hit"] is False
        assert page["total"] == 2 and "Demo.Box::Step" in page["items"][0]

    # Same file, different producer. Neither session can borrow the other's
    # source or cached page, but both retain their own members across queries.
    for name, binding in (("root", {}), ("child", child)):
        refs = call(name + "-references", dict(args, query="references"), **binding)
        assert refs["producer"] == "inspect_managed_artifact" and refs["sha256"] == child_page["sha256"]
        assert refs["total"] == 1 and "name=System" in refs["items"][0]
        assert refs["evidence_reused"] is False and refs["cache_hit"] is False
    last_use = time.monotonic()
    child_next = call("child-next", second, **child)
    root_first = call("root-first", args)
    assert child_next == dict(root_page, evidence_reused=True), child_next
    assert root_first == dict(child_page, evidence_reused=True), root_first

    # Observe expiry in the private profile while both native threads are
    # still open. A tool call or thread/closed here would invalidate the test.
    def snapshots():
        return {path for path in (root / "profile").iterdir() if path.name.startswith("rea-")}

    live = snapshots()
    assert len(live) == 2 and all(path.is_dir() for path in live), "expected two private REA snapshots"
    deadline = time.monotonic() + 35
    while current := snapshots():
        assert current <= live, "REA created an unexpected idle snapshot"
        if time.monotonic() - last_use < 29:
            assert current == live, "REA released a session snapshot too early"
        remaining = deadline - time.monotonic()
        assert remaining > 0, "REA snapshots survived the 30 s idle period"
        time.sleep(min(0.1, remaining))
    elapsed = time.monotonic() - last_use
    assert elapsed >= 29, f"premature REA cleanup after {elapsed:.2f} s"
    rebuilt = call("root-rebuilt", second)
    assert rebuilt == root_page, rebuilt
    fresh, = snapshots()
    assert fresh.is_dir() and fresh not in live
    reused = call("root-reused", args)
    assert reused == root_first, reused
    return round(elapsed, 2)


def inspect(root, suite, tools, messages, threads, progress):
    completed = {}
    seen = set()
    started = time.monotonic()

    def call(key, args, failed=False, *, thread=THREAD, turn=TURN):
        assert key not in seen, key
        seen.add(key)
        # The peer's stdout is reserved for RPC. Record only fixture labels,
        # never arguments, project paths or contents of tool responses.
        label = f"{suite} #{len(seen)} {key}"
        print(f"{time.monotonic() - started:.2f}s start {label}", file=progress, flush=True)
        body = dispatch(key, args, failed, thread, turn)
        print(f"{time.monotonic() - started:.2f}s done  {label}", file=progress, flush=True)
        return body

    def dispatch(key, args, failed, thread, turn):
        rpc = "request-" + key
        material = suite in ("managed", "managed-project") and args.get("view") in ReaInspection.ReaOfficial.managed.VIEWS
        send(id=rpc, method="item/tool/call", params=dict(
            threadId=thread, turnId=turn, callId=key, tool="rea_inspect", arguments=args))
        reply = next(messages)
        assert reply["id"] == rpc and "error" not in reply, key if material or suite == "managed-project" else reply
        result = reply["result"]
        if material:
            ReaInspection.ReaOfficial.managed.private(result)
        assert result["success"] is (not failed), (key, failure_code(result))
        if failed:
            assert set(result) == {"success", "errorMessage"}, key
            text = result["errorMessage"]
            assert isinstance(text, str) and text.strip(), key
            if thread == "unbound":
                assert "ExampleExport" not in text and ReaInspection.SAMPLE not in text
                return
            assert failure_code(result), key
            body = json.loads(text)
            assert isinstance(body.get("message"), str) and body["message"].strip(), key
        else:
            assert set(result) == {"success", "structuredContent"}, key
            body = result["structuredContent"]
            assert isinstance(body, dict), key
            assert body["engine"] == "REA" and body["view"] == args.get("view", "overview"), key
            assert isinstance(body["summary"], str) and body["summary"], key
            assert isinstance(body["items"], list) and all(isinstance(row, str) for row in body["items"]), key
            assert type(body["offset"]) is int and type(body["effective_limit"]) is int, key
            assert type(body["truncated"]) is bool, key
        if material:
            ReaInspection.ReaOfficial.managed.private(body)
        assert body["ok"] is result["success"], key if suite == "managed-project" else (key, body)
        return body

    sample = dict(path=ReaInspection.SAMPLE, view="inspect_native_exports", query="ExampleExport")
    call("unbound", sample, True, thread="unbound")
    preview = json.loads((root / "preview.json").read_bytes())
    response = call("preview", sample, suite == "offline")
    parent, = threads
    child = dict(id="child", cwd=parent["cwd"], parentThreadId=THREAD, source={"subAgent": "other"},
                 projectId=parent["projectId"], modelProvider=parent["modelProvider"],
                 canAcceptDirectInput=False, status={"type": "active"}, turns=[])
    threads.append(child)
    if suite == "runtime":
        activity = dict(id="spawn", type="subAgentActivity", kind="started",
                        agentThreadId=child["id"], agentPath="/root/worker")
        send(method="item/completed", params=dict(threadId=THREAD, turnId=TURN, item=activity))
        metadata = next(messages)
        assert metadata["method"] == "thread/read" and metadata["params"]["threadId"] == child["id"], metadata
        assert metadata["params"]["includeTurns"] is False, metadata
    else:
        send(method="thread/started", params=dict(thread=child))
    inherited = call("child-preview", sample, suite == "offline", thread="child", turn="child-turn")
    if suite == "runtime":
        # The first tool reply must already be bound by the parent activity.
        send(id=metadata["id"], result=dict(thread=child))
    rejected = call("child-outside", dict(path="../q/outside.bin"), True, thread="child", turn="child-turn")
    assert rejected["code"] == "OUT_OF_SCOPE", rejected
    if suite == "collections":
        idle_seconds = check_retained_sessions(root, call)
    send(method="thread/closed", params=dict(threadId="child"))
    child["status"] = {"type": "notLoaded"}
    # A cache hit can only change the provenance of a page.
    for page in (preview, response, inherited):
        page.pop("cache_hit", None)
    assert preview == response == inherited, (preview, response, inherited)

    def exercise_call(key, args, failed):
        body = call(key, args, failed)
        if not failed:
            completed[key] = (args, body)
        return body

    if suite == "managed-project":
        from CheckReaProject import exercise
        evidence = exercise(root, tools, exercise_call)
    else:
        ReaInspection.exercise(root, suite, tools, exercise_call)
        ReaInspection.verify(suite, completed, root)
        evidence = {}
    evidence.update(suite=suite, received=len(seen), verified=len(completed))
    if suite == "collections":
        from ReaEngineeringOfficial import SELECTORS
        evidence.update(idleSeconds=idle_seconds, selectors=sorted(SELECTORS), views=sorted(ReaInspection.inspection_views()),
                        pages=[completed[f"rea-collection-methods-Step-{index}"][1]["items"][0] for index in (0, 1)])
    if suite == "managed":
        evidence["material"] = (root / "material").read_text(encoding="ascii")
    return evidence


def serve(root, peer_progress):
    def mark(name):
        print(time.time_ns() // 1_000_000, "peer", name, file=peer_progress, flush=True)

    mark("launch")
    suite = (root / "suite").read_text(encoding="ascii")
    tools = None
    threads = []
    queried = set()
    messages = incoming(root, threads, suite, queried, mark)
    for request in messages:
        method = request["method"]
        params = request.get("params", {})
        if method == "initialized":
            continue
        if method == "initialize":
            assert params["capabilities"]["optOutNotificationMethods"] == ["turn/diff/updated"]
            result = {"userAgent": "rea-fixture"}
        elif method == "skills/list":
            result = {"data": [], "nextCursor": None}
        elif method == "thread/start":
            check_guidance(params, suite, root)
            mark("catalog.verified")
            assert tools is None and (root / "preview.json").is_file()
            assert "_projectId" not in params and "_profileId" not in params
            assert params["sandbox"] == "read-only" and params["approvalPolicy"] == "on-request"
            assert (root / "p").samefile(params["cwd"])
            project = project_id(root, params["cwd"])
            assert project and params["projectId"] == project
            tools = params["dynamicTools"]
            thread = dict(id=THREAD, cwd=params["cwd"], source="vscode", canAcceptDirectInput=True,
                          projectId=project, modelProvider=params["modelProvider"],
                          status={"type": "idle"}, turns=[])
            result = dict(thread=thread, model=params["model"], modelProvider=params["modelProvider"],
                          sandbox={"type": "readOnly", "networkAccess": False},
                          approvalPolicy=params["approvalPolicy"], approvalsReviewer="user")
        elif method == "thread/queue/add":
            assert set(params) == {"threadId", "clientUserMessageId", "input"}
            assert not threads and params["threadId"] == THREAD and tools is not None
            assert params["input"] == [dict(type="text", text="Inspect the local fixture.")]
            client = params["clientUserMessageId"]
            assert isinstance(client, str) and client.strip()
            submission = dict(id="rea-submission", clientUserMessageId=client,
                              input=params["input"], responsesapiClientMetadata=None)
            turn = dict(id=TURN, status="inProgress", items=[])
            threads.append(thread)
            send(id=request["id"], result=dict(queuedSubmission=submission))
            send(method="thread/queue/changed", params=dict(threadId=THREAD))
            send(method="turn/started", params=dict(threadId=THREAD, turn=turn))
            item = dict(type="userMessage", id="rea-input", clientId=client, content=submission["input"])
            for event in ("item/started", "item/completed"):
                send(method=event, params=dict(threadId=THREAD, turnId=TURN, item=item))
            mark("turn.started")
            with (root / "tool-progress.log").open("x", encoding="utf-8") as tool_progress:
                evidence = inspect(root, suite, tools, messages, threads, tool_progress)
            # The native child must get its own inventory, even when its parent
            # was started with read-only permissions and all three guidance tools.
            expected = set() if suite == "offline" else {THREAD, "child"}
            assert queried == expected, ("MCP inventory by thread", queried)
            with (root / "verified").open("x", encoding="ascii") as marker:
                json.dump(evidence, marker)
            send(method="turn/completed", params=dict(threadId=THREAD, turn=dict(turn, status="completed")))
            mark("turn.completed")
            continue
        else:
            raise AssertionError(method)
        send(id=request["id"], result=result)
        if method == "thread/start":
            mark("thread.replied")


def report_stages(root, start_ms, failed):
    # Wall clock correlates the host with the peer. Only the existing
    # monotonic timers and subprocess timeout determine pass/fail.
    stages = []
    for source in ("view", "peer"):
        path = root / f"rea-{source}.log"
        try:
            lines = path.read_bytes().decode("ascii", "replace").splitlines()
        except OSError:
            continue
        for line in lines:
            # A forced shutdown can leave a partial write.
            match = re.fullmatch(r"(\d{1,16}) (view|peer) ([a-zA-Z./-]+)", line)
            if match:
                stamp, owner, name = match.groups()
                if failed or owner == "view":
                    stages.append((int(stamp) - start_ms, f"{owner}.{name}"))
    stages.sort(key=lambda item: item[0])
    timeline = " ".join(f"{ms:+}ms {name}" for ms, name in stages)
    print("REA host stages", timeline or "(no view or peer marker)",
          file=sys.stderr if failed else sys.stdout, flush=True)


def check(args, root, suite):
    started = time.monotonic()
    print(f"REA {suite} preparing (host limit {HOST_SECONDS[suite]}s)", flush=True)
    try:
        check_host(args, root, suite)
    except Exception:
        progress = root / "tool-progress.log"
        print(f"REA {suite} failed after {time.monotonic() - started:.2f}s", file=sys.stderr)
        if progress.exists():
            print(*progress.read_text(encoding="utf-8").splitlines()[-8:], sep="\n", file=sys.stderr, flush=True)
        raise
    print(f"REA {suite} finished after {time.monotonic() - started:.2f}s", flush=True)


def check_host(args, root, suite):
    preparing = time.monotonic()
    env = {}
    ReaInspection.prepare(root, env, suite, args.agent)
    (root / "suite").write_text(suite, encoding="ascii")
    profile = root / "profile"
    profile.mkdir()
    model = dict(id="fixture", name="Fixture", baseUrl="http://127.0.0.1:9/v1",
                 model="fixture-model", contextWindow=32768)
    (profile / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="ascii")
    start_ms = time.time_ns() // 1_000_000
    print(f"REA {suite} prepared in {time.monotonic() - preparing:.2f}s, "
          f"starting host at {time.strftime('%H:%M:%S', time.localtime(start_ms / 1000))}", flush=True)
    succeeded = False
    try:
        run(args, root, Path(__file__), env=env, timeout=HOST_SECONDS[suite])
        succeeded = True
    finally:
        failure = root / "server-failure.txt"
        report_stages(root, start_ms, not succeeded or failure.exists())
        if failure.exists():
            raise AssertionError(failure.read_text(encoding="utf-8"))
    evidence = json.loads((root / "verified").read_bytes())
    assert evidence["suite"] == suite and evidence["received"] > evidence["verified"]
    assert (evidence["verified"] == 0) == (suite == "offline")
    if suite in ("collections", "managed"):
        assert (root / "preview-verified").is_file()
    assert not list(profile.glob("rea-*")), "REA did not release its private directory"
    assert (root / "p" / ReaInspection.SAMPLE).read_bytes() == ReaInspection.sample()
    print("REA", evidence, flush=True)


if __name__ == "__main__":
    if len(sys.argv) == 1:
        root = Path(os.environ["AGENT_FIXTURE_ROOT"])
        try:
            with (root / "rea-peer.log").open("a", encoding="ascii") as peer_progress:
                serve(root, peer_progress)
        except Exception:
            (root / "server-failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
            raise
    else:
        args = arguments()
        for suite in ("offline", "runtime", "official"):
            with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="rea-" + suite + "-") as folder:
                check(args, Path(folder), suite)
