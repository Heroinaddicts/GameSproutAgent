"""Native app-server boundary. Use real host definitions and the deployed relay policy."""
from functools import lru_cache
import importlib.util
import json
import os
import sys
from pathlib import Path
import uuid


def local_shell(unix_name, unix_path):
    if sys.platform=="darwin":
        return dict(name="zsh",path="/bin/zsh")
    if os.name != "nt":
        return dict(name=unix_name, path=unix_path)
    path = Path(os.environ["CODEX_POWERSHELL_PATH"])
    assert path.is_absolute() and path.parts[-2:] == ("GameSproutCommandHost", "powershell.exe")
    assert path.is_file() and path.parent not in map(Path, os.environ["PATH"].split(os.pathsep))
    return dict(name="powershell", path=str(path))


@lru_cache(maxsize=2)
def _module(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def host_state(profile, name):
    # Read a single generation without blocking an in-flight Windows replacement.
    # Missing, malformed and genuinely inaccessible state must still fail the fixture.
    # Native queue tests also exercise actor lookup without deploying the relay.
    source = Path(__file__).resolve().parents[1] / "Modules/ContextBudgetModule/ticket_context.py"
    return json.loads(_module(source).read_state_bytes(profile / name))


def actor_for(profile, params):
    sessions = host_state(profile, "sessions.json")["sessions"]
    if "threadId" in params:
        bound = [s["id"] for s in sessions if s.get("threadId") == params["threadId"]]
        if bound:
            actor, = bound
            return actor
        # A clean restart can precede the fixture's session index save.
        return params["threadId"].removeprefix("thread-").split("-")[0]
    projects = host_state(profile, "projects.json")["projects"]
    roots = [Path(r).resolve() for r in params["runtimeWorkspaceRoots"]]
    assert roots[0] == Path(params["cwd"]).resolve()
    project, = [p for p in projects if roots[0].is_relative_to(Path(p["path"]).resolve())]
    matches = [s for s in sessions if s["projectId"] == project["id"] and
               [Path(project["path"],d).resolve() for d in s.get("relativeDirectories") or ["."]] == roots]
    if not matches and project.get("additionalDirectories"):
        # A normal main thread can also open the project's explicitly configured roots.
        expected = [Path(project["path"]).resolve(), *(Path(d).resolve() for d in project["additionalDirectories"])]
        if roots == expected:
            matches = [s for s in sessions if s["projectId"] == project["id"] and not s.get("parentSessionId")]
    if not matches and not any(s["projectId"] == project["id"] for s in sessions):
        return str(uuid.uuid5(uuid.UUID("e427b384-2a44-49bb-8104-cea7f0559698"), project["id"]))
    if len(matches) > 1:
        # Coordinator and component may share a directory, but not a role.
        component = "persistent component session" in params["developerInstructions"]
        matches = [s for s in matches if bool(s.get("parentSessionId")) == component]
    actor, = [s["id"] for s in matches]
    return actor


def catalog(params):
    assert not any(k.startswith("mcp_servers.") for k in params["config"])
    functions = params["dynamicTools"]
    table = {t["name"]: t for t in functions}
    assert len(table) == len(functions)
    assert not {"exec_command", "write_stdin"}.intersection(table)
    assert {"read_file", "create_file", "ticket_build", "delegate_tasks", "collaboration_request"} <= table.keys()
    assert all(t["type"] == "function" and not t.get("namespace") and t["inputSchema"] and
               not t["name"].startswith("mcp__") for t in functions)
    return table


def native_item(call, name, arguments, text, ok=True, namespace=None):
    return dict(type="dynamicToolCall", id=call, namespace=namespace, tool=name, arguments=arguments,
                status="completed" if ok else "failed", success=ok, durationMs=1,
                contentItems=[dict(type="inputText", text=text)])


def projected_menu(profile, thread, definitions, turn=None):
    guard = _module(profile / "budget/budget_guard.py")
    registry = guard.read_host_json(profile / "budget/sessions.json")
    actor, = [key for key, a in registry["agents"].items() if a.get("thread") == thread]
    agent = registry["agents"][actor]
    facts = dict(agent["pinnedContext"])
    assert facts["session_id"] == actor
    facts.update(agent_role=agent["role"], agent_id=actor)
    direct = guard.session_workflow(profile, facts, facts["project_id"], actor, thread) if facts.get("session_work") else None
    req = dict(input=[], tools=[dict(type="function", name=name, parameters=t["inputSchema"],
                                     description=t["description"]) for name,t in definitions.items()])
    facts = guard.bind_session_tools(req, facts, registry["projectSessions"], direct)
    if facts.get("verificationOnly"):
        if facts.get("isolated_work_order"):
            work_context = guard.sibling("ticket_context").work_context
            state, _ = work_context(profile, facts, thread, turn, None)
            assert state and state["ticket"]["phase"] in ("starting", "running"), (actor, thread, turn)
            guard.validated_summary(state["workflow"], state["ticket"]["revision"])
            facts["work_state"] = state
            if state["ticket"]["kind"] == "execute":
                guard.workflow_menu(req, state["workflow"], state["activity"].get("lookup_control"))
        guard.verification_menu(req, facts)
    return {t["name"]: dict(definitions[t["name"]], inputSchema=t["parameters"]) for t in req["tools"]}
