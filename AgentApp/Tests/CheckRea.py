"""Exercise the real desktop REA plugin using a private stdio App Server peer."""
import json
import os
from pathlib import Path
import sys
import tempfile
import traceback

from DesktopFixture import GUIDANCE_TOOLS, arguments, handle_project, project_id, run
import ReaInspection


THREAD, TURN = "rea-thread", "rea-turn"


def send(**message):
    print(json.dumps(message), flush=True)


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


def incoming(root, threads):
    # A list refresh can arrive while the peer awaits a tool reply or child metadata.
    for raw in sys.stdin.buffer:
        message = json.loads(raw)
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


def inspect(root, suite, tools, messages, threads):
    completed = {}
    seen = set()

    def call(key, args, failed=False, *, thread=THREAD, turn=TURN):
        assert key not in seen, key
        seen.add(key)
        rpc = "request-" + key
        material = suite in ("managed", "managed-project") and args.get("view") in ReaInspection.ReaOfficial.managed.VIEWS
        send(id=rpc, method="item/tool/call", params=dict(
            threadId=thread, turnId=turn, callId=key, tool="rea_inspect", arguments=args))
        reply = next(messages)
        assert reply["id"] == rpc and "error" not in reply, key if material or suite == "managed-project" else reply
        result = reply["result"]
        if material:
            ReaInspection.ReaOfficial.managed.private(result)
        assert result["success"] is (not failed), key if suite == "managed-project" else (key, result)
        item, = result["contentItems"]
        assert item["type"] == "inputText" and item["text"], key if suite == "managed-project" else item
        if thread == "unbound":
            assert "ExampleExport" not in item["text"]
            return
        body = json.loads(item["text"])
        if material:
            ReaInspection.ReaOfficial.managed.private(body)
        assert body["ok"] is result["success"], key if suite == "managed-project" else (key, body)
        return body

    sample = dict(path=ReaInspection.SAMPLE, view="exports")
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
        evidence.update(selectors=sorted(SELECTORS), views=sorted(ReaInspection.inspection_views()),
                        pages=[completed[f"rea-collection-methods-Step-{index}"][1]["items"][0] for index in (0, 1)])
    if suite == "managed":
        evidence["material"] = (root / "material").read_text(encoding="ascii")
    return evidence


def serve(root):
    suite = (root / "suite").read_text(encoding="ascii")
    tools = None
    threads = []
    messages = incoming(root, threads)
    for request in messages:
        method = request["method"]
        params = request.get("params", {})
        if method == "initialized":
            continue
        if method == "initialize":
            result = {"userAgent": "rea-fixture"}
        elif method == "skills/list":
            result = {"data": [], "nextCursor": None}
        elif method == "thread/start":
            check_guidance(params, suite, root)
            assert tools is None and (root / "preview.json").is_file()
            assert "_projectId" not in params and "_profileId" not in params
            assert params["sandbox"] == "read-only" and (root / "p").samefile(params["cwd"])
            project = project_id(root, params["cwd"])
            assert project and params["projectId"] == project
            tools = params["dynamicTools"]
            thread = dict(id=THREAD, cwd=params["cwd"], source="vscode", canAcceptDirectInput=True,
                          projectId=project, modelProvider=params["modelProvider"],
                          status={"type": "idle"}, turns=[])
            result = dict(thread=thread, model=params["model"], modelProvider=params["modelProvider"],
                          sandbox={"type": "readOnly", "networkAccess": False},
                          approvalPolicy=params["approvalPolicy"])
        elif method == "turn/start":
            assert params["threadId"] == THREAD and params["sandboxPolicy"]["type"] == "readOnly"
            assert params["input"][0]["text"] == "Inspect the local fixture."
            turn = dict(id=TURN, status="inProgress", items=[])
            threads.append(thread)
            send(id=request["id"], result={"turn": turn})
            send(method="turn/started", params=dict(threadId=THREAD, turn=turn))
            evidence = inspect(root, suite, tools, messages, threads)
            with (root / "verified").open("x", encoding="ascii") as marker:
                json.dump(evidence, marker)
            send(method="turn/completed", params=dict(threadId=THREAD, turn=dict(turn, status="completed")))
            continue
        else:
            raise AssertionError(method)
        send(id=request["id"], result=result)


def check(args, root, suite):
    env = {}
    ReaInspection.prepare(root, env, suite, args.agent)
    (root / "suite").write_text(suite, encoding="ascii")
    profile = root / "profile"
    profile.mkdir()
    model = dict(id="fixture", name="Fixture", baseUrl="http://127.0.0.1:9/v1",
                 model="fixture-model", contextWindow=32768)
    (profile / "model-services.json").write_text(
        json.dumps(dict(version=2, defaultId=model["id"], profiles=[model])), encoding="ascii")
    try:
        run(args, root, Path(__file__), env=env, timeout={"official": 285, "collections": 165}.get(suite, 110))
    finally:
        failure = root / "server-failure.txt"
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
            serve(root)
        except Exception:
            (root / "server-failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
            raise
    else:
        args = arguments()
        for suite in ("offline", "runtime", "official"):
            with tempfile.TemporaryDirectory(dir=args.scratch.resolve(), prefix="rea-" + suite + "-") as folder:
                check(args, Path(folder), suite)
